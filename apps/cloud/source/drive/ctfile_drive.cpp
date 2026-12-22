//
// cloud: 城通网盘 (ctfile.com) provider.
//
// 城通网盘只开放 rest.ctfile.com/v1 这一套 JSON 接口，所有请求都要带 session。
// session 不能扫码拿，账号密码 / 短信登录又要先有一份浏览器算出来的
// vc_checksum，所以在主机上直接登录不现实。
//
// 登录因此走「手机网页配对」：Switch 在局域网里起一个只服务配对的小网页，
// 用户用手机打开后填手机号、收短信验证码；主机替他调 /user/auth/login 拿到
// token（就是后续请求要带的 session），校验通过后落盘并通知登录页。
//

#include "cloud/drive/ctfile_drive.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>

#include "cloud/util/sd_share.hpp"
#include "cpr/async.h"
#include "nxkit/http_client.hpp"

#ifdef __SWITCH__
#include <switch.h>
#endif

using json = nlohmann::json;

namespace cloud {

namespace {

const char* kApiBase = "https://rest.ctfile.com/v1";
const char* kUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/142.0.0.0 Safari/537.36";
/// 城通的根目录固定是 d0，与 alist 驱动一致。
const char* kRootId = "d0";
/// 一层目录最多拉这么多页文件，防止服务端忽略 start 时死循环。
constexpr int kMaxFilePages = 60;
/// 配对网页的端口，避开 SD 卡共享用的 18080-18089。
constexpr int kPairFirstPort = 18090;
constexpr int kPairPortTries = 8;
constexpr size_t kMaxHeaderBytes = 8 * 1024;
constexpr size_t kMaxBodyBytes = 8 * 1024;
constexpr int kClientTimeoutSeconds = 10;
constexpr size_t kPairThreadStack = 512 * 1024;

void runAsync(std::function<void()> task) {
    // cpr 的线程池，裸 detached thread 在 Switch 上会崩。
    cpr::async([task = std::move(task)]() mutable {
        try {
            task();
        } catch (const std::exception&) {
        }
    });
}

std::string jsonString(const json& value) {
    if (value.is_string()) return value.get<std::string>();
    if (value.is_number_integer()) return std::to_string(value.get<int64_t>());
    if (value.is_number_unsigned())
        return std::to_string(value.get<uint64_t>());
    if (value.is_number_float()) {
        char buffer[64] = {};
        std::snprintf(buffer, sizeof(buffer), "%.0f", value.get<double>());
        return buffer;
    }
    return std::string();
}

int64_t jsonInt(const json& value) {
    if (value.is_number()) return (int64_t)value.get<double>();
    if (value.is_string()) {
        try {
            return (int64_t)std::stoll(value.get<std::string>());
        } catch (...) {
            return 0;
        }
    }
    return 0;
}

uint64_t jsonUint(const json& value) {
    const int64_t number = jsonInt(value);
    return number > 0 ? (uint64_t)number : 0;
}

std::string jsonText(const json& body, const char* key) {
    if (!body.is_object()) return std::string();
    return jsonString(body.value(key, json()));
}

bool isDigits(const std::string& text) {
    if (text.empty()) return false;
    for (char c : text)
        if (c < '0' || c > '9') return false;
    return true;
}

/// 城通的文件 id 带 f / d 前缀，有些接口只认后面的数字。
std::string stripPrefix(const std::string& id) {
    if (id.size() > 1 && (id[0] == 'd' || id[0] == 'f') && isDigits(id.substr(1)))
        return id.substr(1);
    return id;
}

/// date 字段可能是 unix 秒，也可能是 "YYYY-MM-DD HH:MM:SS"。
int64_t parseDate(const json& value) {
    const int64_t stamp = jsonInt(value);
    if (stamp > 0) return stamp > 100000000000LL ? stamp : stamp * 1000;
    const std::string text = jsonString(value);
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (text.empty() ||
        std::sscanf(text.c_str(), "%d-%d-%d %d:%d:%d", &year, &month, &day,
                    &hour, &minute, &second) != 6)
        return 0;
    std::tm parts{};
    parts.tm_year = year - 1900;
    parts.tm_mon = month - 1;
    parts.tm_mday = day;
    parts.tm_hour = hour;
    parts.tm_min = minute;
    parts.tm_sec = second;
    parts.tm_isdst = -1;
    return (int64_t)std::mktime(&parts) * 1000;
}

json pairError(const std::string& message) {
    return json{{"ok", false}, {"message", message}};
}

std::string trimText(const std::string& text) {
    size_t begin = 0;
    while (begin < text.size() &&
           (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' ||
            text[begin] == '\n'))
        begin++;
    size_t end = text.size();
    while (end > begin &&
           (text[end - 1] == ' ' || text[end - 1] == '\t' ||
            text[end - 1] == '\r' || text[end - 1] == '\n'))
        end--;
    return text.substr(begin, end - begin);
}

// -----------------------------------------------------------------------------
// 配对网页：局域网里只服务一台手机的极简 http 服务
// -----------------------------------------------------------------------------

using PairHandler =
    std::function<json(const std::string& action, const json& body)>;

bool sendAll(int fd, const void* data, size_t length) {
    const char* cursor = static_cast<const char*>(data);
    while (length > 0) {
        const int sent = (int)::send(fd, cursor, length, 0);
        if (sent <= 0) return false;
        cursor += sent;
        length -= (size_t)sent;
    }
    return true;
}

void replyBody(int fd, const char* type, const std::string& body) {
    const std::string head =
        std::string("HTTP/1.1 200 OK\r\nContent-Type: ") + type +
        "\r\nCache-Control: no-store\r\nContent-Length: " +
        std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
    if (!sendAll(fd, head.data(), head.size())) return;
    sendAll(fd, body.data(), body.size());
}

void replyJson(int fd, const json& payload) {
    replyBody(fd, "application/json; charset=utf-8", payload.dump());
}

/// 读一条 http 请求，只支持 GET / POST，body 上限 8KB。
bool readRequest(int fd, std::string& method, std::string& path,
                 std::string& body) {
    std::string data;
    char chunk[1024];
    size_t headEnd = std::string::npos;
    while (headEnd == std::string::npos) {
        if (data.size() > kMaxHeaderBytes) return false;
        const int count = (int)::recv(fd, chunk, sizeof(chunk), 0);
        if (count <= 0) return false;
        data.append(chunk, (size_t)count);
        headEnd = data.find("\r\n\r\n");
    }

    const std::string head = data.substr(0, headEnd);
    const size_t lineEnd = head.find("\r\n");
    const std::string line = head.substr(0, lineEnd);
    const size_t first = line.find(' ');
    const size_t second =
        first == std::string::npos ? std::string::npos : line.find(' ', first + 1);
    if (first == std::string::npos || second == std::string::npos) return false;
    method = line.substr(0, first);
    const std::string target = line.substr(first + 1, second - first - 1);
    const size_t mark = target.find('?');
    path = mark == std::string::npos ? target : target.substr(0, mark);

    size_t contentLength = 0;
    size_t cursor = lineEnd;
    while (cursor != std::string::npos) {
        const size_t start = cursor + 2;
        cursor = head.find("\r\n", start);
        const std::string header = head.substr(
            start, cursor == std::string::npos ? std::string::npos
                                               : cursor - start);
        const size_t colon = header.find(':');
        if (colon == std::string::npos) continue;
        std::string name = header.substr(0, colon);
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        if (name != "content-length") continue;
        contentLength = (size_t)strtoul(header.c_str() + colon + 1, nullptr, 10);
    }
    if (contentLength == 0) return true;
    if (contentLength > kMaxBodyBytes) return false;

    body = data.substr(headEnd + 4);
    while (body.size() < contentLength) {
        const int count = (int)::recv(fd, chunk, sizeof(chunk), 0);
        if (count <= 0) break;
        body.append(chunk, (size_t)count);
    }
    if (body.size() > contentLength) body.resize(contentLength);
    return true;
}

/// 手机上的配对页：两步（发验证码 / 登录），全部 fetch 提交，不刷新页面。
const char* kPairPage = R"PAIR(<!doctype html>
<html lang="zh-CN"><head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<title>AnyCloud · 城通网盘登录</title>
<style>
*{box-sizing:border-box}
body{margin:0;min-height:100vh;padding:26px 18px calc(26px + env(safe-area-inset-bottom));
background:#f7f8fa;color:#111827;-webkit-text-size-adjust:100%;
font:16px/1.55 -apple-system,BlinkMacSystemFont,"PingFang SC","Helvetica Neue",Arial,sans-serif}
.card{max-width:440px;margin:0 auto;background:#fff;border-radius:18px;padding:22px 20px;
box-shadow:0 10px 30px rgba(17,24,39,.08)}
.brand{font-size:12px;letter-spacing:.12em;color:#14be8c;font-weight:700}
h1{font-size:22px;margin:10px 0 6px}
p.lead{margin:0 0 4px;color:#4b5563;font-size:14px}
label{display:block;font-size:13px;color:#6b7280;margin:16px 0 6px}
input{width:100%;height:50px;padding:0 14px;font-size:17px;border:1px solid #e5e7eb;
border-radius:12px;background:#f9fafb;-webkit-appearance:none;appearance:none}
input:focus{outline:none;border-color:#14be8c;background:#fff}
button{width:100%;height:50px;margin-top:18px;border:0;border-radius:12px;background:#14be8c;
color:#fff;font-size:16px;font-weight:600;-webkit-appearance:none}
button:disabled{opacity:.5}
button.ghost{background:#eef7f3;color:#0f9c73;margin-top:10px}
.status{margin-top:14px;font-size:14px;min-height:21px;color:#6b7280}
.status.err{color:#e25656}
.ok{text-align:center;padding:18px 0 8px}
.ok .mark{width:64px;height:64px;line-height:64px;margin:0 auto 12px;border-radius:50%;
background:#eef7f3;color:#14be8c;font-size:34px}
.hide{display:none}
.foot{margin-top:16px;font-size:12px;color:#9ca3af;text-align:center}
</style></head>
<body>
<div class="card">
  <div class="brand">ANYCLOUD · 城通网盘</div>
  <div id="form">
    <h1>手机登录，Switch 自动接管</h1>
    <p class="lead">用城通账号的手机号登录，成功后不用再回主机操作。</p>
    <div id="step1">
      <label for="phone">手机号</label>
      <input id="phone" type="tel" inputmode="numeric" maxlength="11" placeholder="11 位手机号" autocomplete="tel">
      <button id="send">发送验证码</button>
    </div>
    <div id="step2" class="hide">
      <label for="code">短信验证码</label>
      <input id="code" type="tel" inputmode="numeric" maxlength="6" placeholder="6 位验证码" autocomplete="one-time-code">
      <button id="login">登录并完成配对</button>
      <button id="resend" class="ghost">重新发送验证码</button>
    </div>
    <div id="status" class="status"></div>
  </div>
  <div id="done" class="hide ok">
    <div class="mark">&#10003;</div>
    <h1>配对成功</h1>
    <p class="lead">可以回到 Switch 了，网盘已经登录。</p>
  </div>
  <div class="foot">凭据只写入这台 Switch，不会上传到别处。</div>
</div>
<script>
var step1 = document.getElementById("step1");
var step2 = document.getElementById("step2");
var status = document.getElementById("status");
var phone = document.getElementById("phone");
var code = document.getElementById("code");

function show(text, isError) {
  status.textContent = text || "";
  status.className = "status" + (isError ? " err" : "");
}
function busy(state) {
  var list = document.querySelectorAll("button");
  for (var i = 0; i < list.length; i++) list[i].disabled = state;
}
function validPhone() {
  return /^1\d{10}$/.test(phone.value.trim());
}
async function post(path, data) {
  var res = await fetch(path, {
    method: "POST",
    headers: {"Content-Type": "application/json"},
    body: JSON.stringify(data)
  });
  return res.json();
}
async function sendCode() {
  if (!validPhone()) { show("请填写 11 位手机号", true); return; }
  busy(true);
  show("正在发送验证码…");
  try {
    var r = await post("/api/send", {phone: phone.value.trim()});
    if (!r.ok) { show(r.message || "发送失败，请重试", true); return; }
    step1.classList.add("hide");
    step2.classList.remove("hide");
    show("验证码已发送，请查看短信");
    code.focus();
  } catch (e) {
    show("连接中断，请确认手机和 Switch 在同一 Wi-Fi", true);
  } finally {
    busy(false);
  }
}
async function login() {
  if (!validPhone()) { show("请填写 11 位手机号", true); return; }
  if (code.value.trim().length < 4) { show("请填写短信里的验证码", true); return; }
  busy(true);
  show("正在登录…");
  try {
    var r = await post("/api/login", {phone: phone.value.trim(), code: code.value.trim()});
    if (!r.ok) { show(r.message || "登录失败，请重试", true); return; }
    document.getElementById("form").classList.add("hide");
    document.getElementById("done").classList.remove("hide");
  } catch (e) {
    show("连接中断，请确认手机和 Switch 在同一 Wi-Fi", true);
  } finally {
    busy(false);
  }
}
document.getElementById("send").onclick = sendCode;
document.getElementById("resend").onclick = sendCode;
document.getElementById("login").onclick = login;
code.addEventListener("keydown", function (e) { if (e.key === "Enter") login(); });
</script>
</body></html>
)PAIR";

/// 只服务配对页的小 http 服务。跨 provider 复用，所以做成进程级单例，
/// 生命周期与进程一致，不会有线程回头访问已销毁的 provider。
class PairServer {
public:
    static PairServer& instance() {
        static PairServer server;
        return server;
    }

    /// 起监听并换上新的处理函数，成功返回手机要访问的地址。
    std::string start(PairHandler handler, std::string& error) {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->handler = std::move(handler);
        if (this->listenFd >= 0) return this->urlLocked();

        const std::string address = SdShare::localAddress();
        if (address.empty()) {
            error = "cloud/pairing/err_network";
            this->handler = nullptr;
            return std::string();
        }

#ifdef __SWITCH__
        // 引用计数，curl 一般已经把它初始化过了。
        socketInitializeDefault();
#endif

        int listener = -1;
        int port = 0;
        for (int i = 0; i < kPairPortTries && listener < 0; i++) {
            const int candidate = (int)::socket(AF_INET, SOCK_STREAM, 0);
            if (candidate < 0) break;
            int reuse = 1;
            ::setsockopt(candidate, SOL_SOCKET, SO_REUSEADDR, &reuse,
                         sizeof(reuse));
            struct sockaddr_in bindAddress;
            memset(&bindAddress, 0, sizeof(bindAddress));
            bindAddress.sin_family = AF_INET;
            bindAddress.sin_port = htons((uint16_t)(kPairFirstPort + i));
            bindAddress.sin_addr.s_addr = htonl(INADDR_ANY);
            if (::bind(candidate, (struct sockaddr*)&bindAddress,
                       sizeof(bindAddress)) != 0 ||
                ::listen(candidate, 4) != 0) {
                ::close(candidate);
                continue;
            }
            listener = candidate;
            port = kPairFirstPort + i;
        }
        if (listener < 0) {
            error = "cloud/pairing/err_port";
            this->handler = nullptr;
            return std::string();
        }

        this->listenFd = listener;
        this->port = port;
        this->host = address;

        pthread_attr_t attr;
        pthread_t thread;
        bool started = false;
        if (pthread_attr_init(&attr) == 0) {
            pthread_attr_setstacksize(&attr, kPairThreadStack);
            started = pthread_create(&thread, &attr, &PairServer::acceptEntry,
                                     this) == 0;
            pthread_attr_destroy(&attr);
        }
        if (!started) {
            ::close(listener);
            this->listenFd = -1;
            this->port = 0;
            this->handler = nullptr;
            error = "cloud/pairing/err_thread";
            return std::string();
        }
        // 线程自己会在监听关掉后退出，不需要 join。
        pthread_detach(thread);
        return this->urlLocked();
    }

    void stop() {
        int listener = -1;
        {
            std::lock_guard<std::mutex> lock(this->mutex);
            listener = this->listenFd;
            this->listenFd = -1;
            this->port = 0;
            this->handler = nullptr;
        }
        if (listener >= 0) {
            ::shutdown(listener, SHUT_RDWR);
            ::close(listener);
        }
    }

    std::string url() const {
        std::lock_guard<std::mutex> lock(this->mutex);
        return this->listenFd >= 0 ? this->urlLocked() : std::string();
    }

private:
    PairServer() = default;

    std::string urlLocked() const {
        return "http://" + this->host + ":" + std::to_string(this->port);
    }

    static void* acceptEntry(void* arg) {
        PairServer* server = static_cast<PairServer*>(arg);
        try {
            while (true) {
                int listener = -1;
                {
                    std::lock_guard<std::mutex> lock(server->mutex);
                    listener = server->listenFd;
                }
                if (listener < 0) break;

                const int client = (int)::accept(listener, nullptr, nullptr);
                if (client < 0) {
                    if (errno == EINTR) continue;
                    std::lock_guard<std::mutex> lock(server->mutex);
                    if (server->listenFd < 0) break;
                    ::usleep(20 * 1000);
                    continue;
                }
#ifdef SO_NOSIGPIPE
                int noSignal = 1;
                ::setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &noSignal,
                             sizeof(noSignal));
#endif
                struct timeval timeout;
                timeout.tv_sec = kClientTimeoutSeconds;
                timeout.tv_usec = 0;
                ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                             sizeof(timeout));
                ::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout,
                             sizeof(timeout));
                server->serve(client);
                ::close(client);
            }
        } catch (...) {
        }
        return nullptr;
    }

    void serve(int fd) {
        std::string method;
        std::string path;
        std::string body;
        if (!readRequest(fd, method, path, body)) {
            replyJson(fd, pairError("请求不完整，请刷新手机页面"));
            return;
        }
        if (method == "GET" && (path == "/" || path == "/index.html")) {
            replyBody(fd, "text/html; charset=utf-8", kPairPage);
            return;
        }
        if (method == "GET") {
            replyJson(fd, pairError("页面不存在"));
            return;
        }
        if (method != "POST") {
            replyJson(fd, pairError("不支持的请求"));
            return;
        }

        PairHandler handler;
        {
            std::lock_guard<std::mutex> lock(this->mutex);
            handler = this->handler;
        }
        if (!handler) {
            replyJson(fd, pairError("主机已经停止等待，请回到 Switch 重新进入登录页"));
            return;
        }

        std::string action;
        if (path == "/api/send")
            action = "send";
        else if (path == "/api/login")
            action = "login";
        if (action.empty()) {
            replyJson(fd, pairError("页面不存在"));
            return;
        }

        json request = json::parse(body, nullptr, false);
        if (request.is_discarded() || !request.is_object()) request = json::object();

        json result;
        try {
            result = handler(action, request);
        } catch (const std::exception&) {
            result = pairError("处理失败，请重试");
        }
        if (!result.is_object()) result = pairError("处理失败，请重试");
        replyJson(fd, result);
    }

    mutable std::mutex mutex;
    PairHandler handler;
    int listenFd = -1;
    int port = 0;
    std::string host;
};

}  // namespace

// -----------------------------------------------------------------------------
// 生命周期
// -----------------------------------------------------------------------------

CtfileDrive::CtfileDrive(const Connection& connection)
    : connection(connection), store("ctfile", connection.id) {}

CtfileDrive::~CtfileDrive() {
    *this->alive = false;
    this->stopPairing();
}

void CtfileDrive::loadCredentials() {
    // 凭证每次现读 AuthStore，这里不需要预热。
}

std::string CtfileDrive::session() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->store.get("session");
}

std::string CtfileDrive::nickname() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->store.get("nickname");
}

bool CtfileDrive::isLoggedIn() const { return !this->session().empty(); }

void CtfileDrive::logout() {
    std::lock_guard<std::mutex> lock(this->mutex);
    this->store.remove("session");
    this->store.remove("nickname");
    {
        std::lock_guard<std::mutex> cacheLock(this->cacheMutex);
        this->cachedDir.clear();
        this->cachedFiles.clear();
    }
}

std::string CtfileDrive::playbackHeaders() const {
    // 直链是 CDN 的临时地址，只补上 UA。
    return std::string("User-Agent: ") + kUserAgent;
}

// -----------------------------------------------------------------------------
// 手机网页配对
// -----------------------------------------------------------------------------

void CtfileDrive::qrToken(
    std::function<void(const std::string&, const std::string&,
                       const std::string&)> callback) {
    callback("", "", "城通网盘: 请在手机上完成网页登录");
}

void CtfileDrive::qrPoll(
    const std::string&,
    std::function<void(QrStatus, const std::string&)> callback) {
    callback(QrStatus::Expired, "城通网盘: 请在手机上完成网页登录");
}

std::string CtfileDrive::pairingUrl() const { return PairServer::instance().url(); }

void CtfileDrive::startPairing(
    std::function<void(const std::string& error)> callback) {
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->pairCallback = callback;
    }

    std::string error;
    const std::string url = PairServer::instance().start(
        [this, alive = this->alive](const std::string& action, const json& body) {
            if (!*alive) return pairError("主机已经停止等待");
            if (action == "send")
                return this->pairSendCode(trimText(jsonText(body, "phone")));
            return this->pairLogin(trimText(jsonText(body, "phone")),
                                   trimText(jsonText(body, "code")));
        },
        error);

    if (!url.empty()) return;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->pairCallback = nullptr;
    }
    if (callback) callback(error.empty() ? "cloud/pairing/err_port" : error);
}

void CtfileDrive::stopPairing() {
    PairServer::instance().stop();
    std::lock_guard<std::mutex> lock(this->mutex);
    this->pairCallback = nullptr;
}

json CtfileDrive::pairSendCode(const std::string& phone) {
    if (phone.size() != 11 || !isDigits(phone))
        return pairError("请填写 11 位手机号");

    json out;
    std::string error;
    if (!this->postRaw("", "/user/auth/login_sms_code", {{"phone", phone}}, out,
                       error))
        return pairError(error);

    const std::string timestamp = jsonString(out.value("vc_timestamp", json()));
    const std::string checksum = jsonString(out.value("vc_checksum", json()));
    if (timestamp.empty() || checksum.empty())
        return pairError("城通网盘没有返回验证码信息，请稍后重试");

    {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->pendingPhone = phone;
        this->pendingTimestamp = timestamp;
        this->pendingChecksum = checksum;
    }
    return json{{"ok", true}};
}

json CtfileDrive::pairLogin(const std::string& phone, const std::string& code) {
    if (code.empty()) return pairError("请填写短信验证码");

    std::string timestamp;
    std::string checksum;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (this->pendingPhone != phone || this->pendingChecksum.empty())
            return pairError("验证码已失效，请重新发送");
        timestamp = this->pendingTimestamp;
        checksum = this->pendingChecksum;
    }

    json out;
    std::string error;
    json body = {{"phone", phone}, {"verifyCode", code}};
    body["vc_timestamp"] = (int64_t)std::strtoll(timestamp.c_str(), nullptr, 10);
    body["vc_checksum"] = checksum;
    if (!this->postRaw("", "/user/auth/login", body, out, error))
        return pairError(error);

    const std::string token = jsonString(out.value("token", json()));
    if (token.empty()) return pairError("城通网盘没有返回登录凭据，请重试");

    // 拿 profile 验一次 token，顺便把昵称记下来给「我的」页用。
    json profile;
    if (!this->postRaw(token, "/user/info/profile", json::object(), profile,
                       error))
        return pairError(error);
    std::string name = jsonString(profile.value("nick_name", json()));
    if (name.empty()) name = jsonString(profile.value("username", json()));

    {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->store.set("session", token);
        if (!name.empty()) this->store.set("nickname", name);
        this->pendingChecksum.clear();
        this->pendingTimestamp.clear();
        this->pendingPhone.clear();
    }

    std::function<void(const std::string&)> callback;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        callback = this->pairCallback;
    }
    if (callback) callback("");

    json response = {{"ok", true}};
    if (!name.empty()) response["nickname"] = name;
    return response;
}

// -----------------------------------------------------------------------------
// 请求
// -----------------------------------------------------------------------------

bool CtfileDrive::postRaw(const std::string& session, const std::string& path,
                          const json& body, json& out, std::string& error) const {
    nxkit::HttpClient client;
    client.setBaseUrl(kApiBase);
    client.setHeader("User-Agent", kUserAgent);
    client.setHeader("Accept", "application/json");
    client.setTimeout(20000);

    json payload = body.is_object() ? body : json::object();
    // 城通的 session 走 body，登录接口自己不需要。
    if (!session.empty()) payload["session"] = session;

    nxkit::HttpResult result = client.postJson(path, {}, payload);
    if (!result.ok && result.status == 0) {
        error = "城通网盘: 网络请求失败，请检查网络后重试";
        return false;
    }
    out = result.json();
    if (out.is_discarded() || !out.is_object()) {
        error = "城通网盘: 服务器返回了无法解析的数据";
        return false;
    }

    const int status = (int)jsonInt(out.value("code", json(200)));
    if (status == 401) {
        error = "未登录或登录已过期，请在手机上重新配对登录";
        return false;
    }
    if (status != 0 && status != 200) {
        std::string message = jsonString(out.value("message", json()));
        if (message.empty()) message = "接口返回 code " + std::to_string(status);
        error = "城通网盘: " + message;
        return false;
    }
    return true;
}

bool CtfileDrive::call(const std::string& path, const json& body, json& out,
                       std::string& error) const {
    const std::string token = this->session();
    if (token.empty()) {
        error = "未登录，请在手机上重新配对登录";
        return false;
    }
    return this->postRaw(token, path, body, out, error);
}

// -----------------------------------------------------------------------------
// 账号
// -----------------------------------------------------------------------------

void CtfileDrive::accountInfo(
    std::function<void(const AccountInfo&, const std::string&)> callback) {
    runAsync([this, callback] {
        AccountInfo info;
        info.nickname = this->nickname();

        json profile;
        std::string error;
        if (!this->call("/user/info/profile", json::object(), profile, error))
            return callback(info, error);
        const std::string name = jsonString(profile.value("nick_name", json()));
        if (!name.empty()) info.nickname = name;
        info.memberType = jsonString(profile.value("group_name", json()));
        const std::string avatar =
            jsonString(profile.value("avatar_url", json()));
        if (!avatar.empty()) info.avatarUrl = avatar;

        // 容量是公有云 + 私有云两块加起来的。
        json quota;
        if (!this->call("/user/info/quota", json::object(), quota, error))
            return callback(info, error);
        info.totalCapacity = jsonUint(quota.value("max_storage", json())) +
                             jsonUint(quota.value("max_private_storage", json()));
        info.usedCapacity = jsonUint(quota.value("space_used", json())) +
                            jsonUint(quota.value("private_space_used", json()));
        callback(info, "");
    });
}

// -----------------------------------------------------------------------------
// 文件
// -----------------------------------------------------------------------------

bool CtfileDrive::fetchFolder(const std::string& dirId,
                              std::vector<DriveFile>& files,
                              std::string& error) {
    files.clear();
    json folders;
    if (!this->call("/public/folder/list",
                    {{"folder_id", dirId}, {"orderby", "az"}}, folders, error))
        return false;
    for (const auto& item : folders.value("results", json::array())) {
        DriveFile file;
        file.id = jsonString(item.value("key", json()));
        file.name = jsonString(item.value("name", json()));
        file.isDir = true;
        file.updatedAt = parseDate(item.value("date", json()));
        if (file.id.empty() || file.name.empty()) continue;
        files.push_back(std::move(file));
    }

    // 文件接口按 start 推进，一直拉到空页或者服务端不再往前走。
    int start = 0;
    std::string previousFirst;
    for (int page = 0; page < kMaxFilePages; page++) {
        json listing;
        if (!this->call("/public/file/list",
                        {{"folder_id", dirId}, {"start", start},
                         {"orderby", "az"}},
                        listing, error))
            return false;
        const json items = listing.value("results", json::array());
        if (items.empty()) break;

        const std::string firstKey =
            jsonString(items.front().value("key", json()));
        if (page > 0 && firstKey == previousFirst) break;
        previousFirst = firstKey;

        for (const auto& item : items) {
            DriveFile file;
            file.id = jsonString(item.value("key", json()));
            file.name = jsonString(item.value("name", json()));
            file.size = jsonUint(item.value("size", json()));
            file.updatedAt = parseDate(item.value("date", json()));
            file.thumb = jsonString(item.value("imgsrc", json()));
            if (file.id.empty() || file.name.empty()) continue;
            files.push_back(std::move(file));
        }
        start += (int)items.size();
    }
    return true;
}

void CtfileDrive::listFiles(
    const std::string& dirId, int page, int pageSize,
    std::function<void(const std::vector<DriveFile>&, int,
                       const std::string&)> callback) {
    const std::string dir = dirId.empty() ? kRootId : dirId;
    const int size = std::max(pageSize, 1);
    const int current = std::max(page, 1);

    runAsync([this, dir, size, current, callback] {
        std::vector<DriveFile> all;
        bool cachedDirHit = false;
        {
            std::lock_guard<std::mutex> lock(this->cacheMutex);
            if (current > 1 && this->cachedDir == dir) {
                all = this->cachedFiles;
                cachedDirHit = true;
            }
        }
        if (!cachedDirHit) {
            std::string error;
            if (!this->fetchFolder(dir, all, error))
                return callback(std::vector<DriveFile>{}, -1, error);
            std::lock_guard<std::mutex> lock(this->cacheMutex);
            this->cachedDir = dir;
            this->cachedFiles = all;
        }

        const size_t begin = (size_t)(current - 1) * (size_t)size;
        std::vector<DriveFile> slice;
        for (size_t i = begin; i < all.size() && (int)slice.size() < size; i++)
            slice.push_back(all[i]);
        callback(slice, (int)all.size(), "");
    });
}

void CtfileDrive::downloadInfo(
    const std::string& fileId,
    std::function<void(const std::string&, const std::string&,
                       const std::string&)> callback) {
    runAsync([this, fileId, callback] {
        json out;
        std::string error;
        const std::string stripped = stripPrefix(fileId);
        bool ok = this->call("/public/file/fetch_url", {{"file_id", stripped}},
                             out, error);
        // 两种写法都试一次，服务端对 id 前缀的容忍度不一致。
        if (!ok && stripped != fileId)
            ok = this->call("/public/file/fetch_url", {{"file_id", fileId}}, out,
                            error);
        if (!ok) return callback("", "", error);

        std::string url = jsonString(out.value("download_url", json()));
        if (url.empty()) return callback("", "", "城通网盘: 没有拿到下载地址");
        callback(url, this->playbackHeaders(), "");
    });
}

void CtfileDrive::videoStreams(
    const std::string&,
    std::function<void(const std::vector<VideoStream>&, const std::string&,
                       const std::string&)> callback) {
    // 城通没有转码流，播放器会回落到 downloadInfo()。
    callback({}, "", "");
}

// -----------------------------------------------------------------------------
// 文件操作
// -----------------------------------------------------------------------------

void CtfileDrive::makeDir(const std::string& parentId, const std::string& name,
                          SimpleCallback callback) {
    runAsync([this, parentId, name, callback] {
        json out;
        std::string error;
        const std::string parent = parentId.empty() ? kRootId : parentId;
        const bool ok = this->call(
            "/public/folder/create",
            {{"folder_id", parent},
             {"name", name},
             {"description", ""},
             {"is_hidden", false}},
            out, error);
        if (!ok) return callback(error);
        {
            std::lock_guard<std::mutex> lock(this->cacheMutex);
            this->cachedDir.clear();
            this->cachedFiles.clear();
        }
        callback("");
    });
}

void CtfileDrive::rename(const std::string& fileId, const std::string& newName,
                         SimpleCallback callback) {
    runAsync([this, fileId, newName, callback] {
        // 目录 id 带 d 前缀，文件带 f 前缀，城通这两个改名接口是分开的。
        const bool folder = !fileId.empty() && fileId[0] == 'd';
        json out;
        std::string error;
        const bool ok =
            folder ? this->call("/public/folder/modify_meta",
                                {{"folder_id", fileId},
                                 {"name", newName},
                                 {"is_rename", true}},
                                out, error)
                   : this->call("/public/file/modify_meta",
                                {{"file_id", stripPrefix(fileId)},
                                 {"name", newName}},
                                out, error);
        if (!ok) return callback(error);
        {
            std::lock_guard<std::mutex> lock(this->cacheMutex);
            this->cachedDir.clear();
            this->cachedFiles.clear();
        }
        callback("");
    });
}

void CtfileDrive::remove(const std::vector<std::string>& fileIds,
                         SimpleCallback callback) {
    if (fileIds.empty()) return callback("");
    runAsync([this, fileIds, callback] {
        std::string ids;
        for (const auto& id : fileIds) {
            if (!ids.empty()) ids += ",";
            ids += id;
        }
        json out;
        std::string error;
        if (!this->call("/public/file/delete", {{"ids", ids}}, out, error))
            return callback(error);
        {
            std::lock_guard<std::mutex> lock(this->cacheMutex);
            this->cachedDir.clear();
            this->cachedFiles.clear();
        }
        callback("");
    });
}

void CtfileDrive::move(const std::vector<std::string>& fileIds,
                       const std::string& targetDirId, SimpleCallback callback) {
    if (fileIds.empty()) return callback("");
    runAsync([this, fileIds, targetDirId, callback] {
        std::string ids;
        for (const auto& id : fileIds) {
            if (!ids.empty()) ids += ",";
            ids += id;
        }
        json out;
        std::string error;
        const std::string target = targetDirId.empty() ? kRootId : targetDirId;
        if (!this->call("/public/file/move",
                        {{"ids", ids}, {"folder_id", target}}, out, error))
            return callback(error);
        {
            std::lock_guard<std::mutex> lock(this->cacheMutex);
            this->cachedDir.clear();
            this->cachedFiles.clear();
        }
        callback("");
    });
}

}  // namespace cloud
