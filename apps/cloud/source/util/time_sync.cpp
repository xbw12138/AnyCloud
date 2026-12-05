//
// cloud: internet clock sync.
//

#include "cloud/util/time_sync.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

#include <cpr/async.h>

#ifdef __SWITCH__
#include <switch.h>
#endif

#include "cloud/util/error_log.hpp"
#include "nxkit/http_client.hpp"

#ifdef __SWITCH__
// libnx picks the time session from this global (time:u by default). Writing
// the clock needs the system session, so it is switched and re-opened here:
// that is how a homebrew process gets write access without being a sysmodule.
extern "C" u32 __nx_time_service_type;
#endif

namespace cloud {

namespace {

/// Any http server answers with a "date" header, so the app's own backend is
/// preferred and a plain-http host is kept as a fallback for networks that
/// block it.
const char* kTimeSources[] = {
    "https://ecfun.cc/api/v1/apps/cloud",
    "http://www.baidu.com/",
};

/// Days since 1970-01-01 of a proleptic Gregorian date (Howard Hinnant's
/// days_from_civil). newlib has no timegm, and the header is always UTC.
int64_t daysFromCivil(int year, int month, int day) {
    year -= month <= 2 ? 1 : 0;
    const int era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = (unsigned)(year - era * 400);
    const unsigned doy = (153u * (unsigned)(month + (month > 2 ? -3 : 9)) + 2u) /
                             5u +
                         (unsigned)day - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

int monthIndex(const std::string& name) {
    static const char* kNames[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                   "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    for (int i = 0; i < 12; i++)
        if (name == kNames[i]) return i + 1;
    return 0;
}

/// Parses an RFC 1123 date: "Fri, 05 Dec 2026 13:00:00 GMT".
bool parseHttpDate(const std::string& text, int64_t& epoch) {
    const size_t comma = text.find(',');
    if (comma == std::string::npos) return false;
    int day = 0, year = 0, hour = 0, minute = 0, second = 0;
    char month[8] = {0};
    if (sscanf(text.c_str() + comma + 1, " %d %7s %d %d:%d:%d", &day, month,
               &year, &hour, &minute, &second) != 6)
        return false;
    const int mon = monthIndex(month);
    // A wrong date is worse than none: reject anything outside a sane range.
    if (mon == 0 || day < 1 || day > 31 || year < 2020 || year > 2100) return false;
    if (hour > 23 || minute > 59 || second > 60) return false;
    epoch = daysFromCivil(year, mon, day) * 86400 + hour * 3600 + minute * 60 +
            second;
    return true;
}

#ifdef __SWITCH__
/// Re-opens the time service with `serviceType` and writes the clock.
Result setClock(u32 serviceType, int64_t epoch) {
    __nx_time_service_type = serviceType;
    timeExit();
    Result rc = timeInitialize();
    if (R_FAILED(rc)) return rc;
    rc = timeSetCurrentTime(TimeType_NetworkSystemClock, (u64)epoch);
    if (R_FAILED(rc)) rc = timeSetCurrentTime(TimeType_UserSystemClock, (u64)epoch);
    return rc;
}
#endif

bool applyClock(int64_t epoch, unsigned& resultCode) {
#ifdef __SWITCH__
    // Clouds and the store only read the network clock, so the user clock is
    // only a fallback. The session type that worked is kept afterwards.
    Result rc = setClock(TimeServiceType_System, epoch);
    if (R_FAILED(rc)) rc = setClock(TimeServiceType_User, epoch);
    resultCode = (unsigned)rc;
    return R_SUCCEEDED(rc);
#else
    (void)epoch;
    resultCode = 0;
    return false;
#endif
}

}  // namespace

void syncInternetTime(std::function<void(bool applied, int64_t epoch)> callback) {
    cpr::async([callback = std::move(callback)] {
        for (const char* url : kTimeSources) {
            nxkit::HttpClient client;
            client.setTimeout(6000);
            const nxkit::HttpResult result = client.get(url);
            if (!result.ok) continue;

            const auto it = result.headers.find("date");
            if (it == result.headers.end()) continue;

            int64_t epoch = 0;
            if (!parseHttpDate(it->second, epoch)) continue;

            unsigned resultCode = 0;
            const bool applied = applyClock(epoch, resultCode);
            char line[160];
            snprintf(line, sizeof(line), "time: 同步%s rc=0x%x epoch=%lld",
                     applied ? "成功" : "失败", resultCode,
                     (long long)epoch);
            ErrorLog::instance().write(line);
            callback(applied, epoch);
            return;
        }
        ErrorLog::instance().write("time: 无法获取网络时间");
        callback(false, 0);
    });
}

}  // namespace cloud
