//
// cloud: fullscreen image viewer (L/R to flip pages).
//

#include "cloud/pages/image_viewer.hpp"

#include <exception>

#include "cloud/ui/loading_spinner.hpp"
#include "cpr/async.h"
#include "nxkit/http_client.hpp"

using namespace brls::literals;

namespace cloud {

namespace {

/// Baidu refuses plain GETs on some PCS links with 403 "user is not
/// authorized" and only answers bounded range requests for files it has not
/// fully cached on the node, so the image is pulled in 4 MB chunks and
/// stitched together. Returns the bytes and reports failure through `error`.
std::string fetchBaiduImage(const std::string& url, const std::string& headers,
                            std::string& error) {
    constexpr size_t kChunk = 4 * 1024 * 1024;
    constexpr size_t kLimit = 256 * 1024 * 1024;
    std::string body;
    uint64_t total = 0;
    while (true) {
        nxkit::HttpClient client;
        client.setHeaderBlock(headers);
        client.setTimeout(30000);
        const size_t offset = body.size();
        client.setHeader("Range", "bytes=" + std::to_string(offset) + "-" +
                                      std::to_string(offset + kChunk - 1));
        nxkit::HttpResult result = client.get(url);
        if (!result.ok) {
            error = result.error.empty()
                        ? "HTTP " + std::to_string(result.status)
                        : result.error;
            return std::string();
        }
        if (total == 0) {
            auto it = result.headers.find("content-range");
            if (it != result.headers.end()) {
                size_t slash = it->second.find('/');
                if (slash != std::string::npos) {
                    try {
                        total = std::stoull(it->second.substr(slash + 1));
                    } catch (...) {
                    }
                }
            }
        }
        body += result.body;
        // 200 means the server ignored the range and sent everything.
        if (result.status != 206) break;
        if (total > 0 && body.size() >= total) break;
        if (result.body.size() < kChunk) break;
        if (body.size() > kLimit) {
            error = "image too large";
            return std::string();
        }
    }
    if (body.empty()) error = "empty body";
    return body;
}

}  // namespace

ImageViewer::ImageViewer(std::shared_ptr<DriveProvider> provider,
                         std::vector<DriveFile> images, size_t index)
    : provider(std::move(provider)),
      images(std::move(images)),
      index(index) {
    this->setAxis(brls::Axis::COLUMN);
    this->setGrow(1);
    // A photo looks best on a neutral black canvas, and it keeps the letterbox
    // and the loading state from flashing the theme background.
    this->setBackgroundColor(nvgRGB(0, 0, 0));
    // Own the focus so the list cell behind us stops drawing its highlight.
    this->setFocusable(true);
    this->setHideHighlight(true);

    this->image = new brls::Image();
    this->image->setGrow(1);
    this->image->setScalingType(brls::ImageScalingType::FIT);
    this->addView(this->image);

    // Waiting is shown in the middle of the picture, like the player, so the
    // photo keeps the whole screen instead of leaving a strip at the bottom.
    this->spinner = new LoadingSpinner();
    this->spinner->setCaption("cloud/image/loading"_i18n);
    this->spinner->setPositionType(brls::PositionType::ABSOLUTE);
    this->spinner->setPositionLeftPercentage(50);
    this->spinner->setPositionTopPercentage(50);
    this->spinner->setTranslationX(-42);
    this->spinner->setTranslationY(-42);
    this->spinner->setVisibility(brls::Visibility::GONE);
    this->addView(this->spinner);

    this->errorLabel = new brls::Label();
    this->errorLabel->setFontSize(18);
    this->errorLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    this->errorLabel->setPositionType(brls::PositionType::ABSOLUTE);
    this->errorLabel->setPositionLeft(48);
    this->errorLabel->setPositionRight(48);
    this->errorLabel->setPositionTopPercentage(50);
    this->errorLabel->setVisibility(brls::Visibility::GONE);
    this->addView(this->errorLabel);

    // Page counter, a corner overlay so it never takes layout space.
    this->counterLabel = new brls::Label();
    this->counterLabel->setFontSize(16);
    this->counterLabel->setWidth(200);
    this->counterLabel->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
    this->counterLabel->setTextColor(nvgRGBA(255, 255, 255, 170));
    this->counterLabel->setPositionType(brls::PositionType::ABSOLUTE);
    this->counterLabel->setPositionTop(18);
    this->counterLabel->setPositionRight(24);
    this->counterLabel->setVisibility(brls::Visibility::GONE);
    this->addView(this->counterLabel);

    this->registerAction(
        "cloud/image/prev"_i18n, brls::BUTTON_LB,
        [this](brls::View*) -> bool {
            if (this->images.empty()) return true;
            this->index =
                (this->index + this->images.size() - 1) % this->images.size();
            this->showCurrent();
            return true;
        });
    this->registerAction(
        "cloud/image/next"_i18n, brls::BUTTON_RB,
        [this](brls::View*) -> bool {
            if (this->images.empty()) return true;
            this->index = (this->index + 1) % this->images.size();
            this->showCurrent();
            return true;
        });

    this->registerAction(
        "", brls::BUTTON_B,
        [](brls::View*) -> bool {
            brls::Application::popActivity();
            return true;
        },
        true);

    this->showCurrent();
}

ImageViewer::~ImageViewer() { *this->alive = false; }

void ImageViewer::showCurrent() {
    if (this->index >= this->images.size()) return;
    const DriveFile file = this->images[this->index];
    const size_t generation = ++this->generation;

    this->image->clear();
    this->errorLabel->setVisibility(brls::Visibility::GONE);
    this->counterLabel->setVisibility(brls::Visibility::GONE);

    // Local files (SD card, downloads) are read straight from disk: their id
    // is a filesystem path, there is no url to fetch first.
    if (this->provider && this->provider->kind() == "local") {
        this->spinner->setVisibility(brls::Visibility::GONE);
        this->image->setImageFromFile(file.id);
        this->counterLabel->setText(std::to_string(this->index + 1) + " / " +
                                    std::to_string(this->images.size()));
        this->counterLabel->setVisibility(brls::Visibility::VISIBLE);
        return;
    }

    this->spinner->setVisibility(brls::Visibility::VISIBLE);

    this->provider->downloadInfo(
        file.id,
        [this, alive = this->alive, generation](
            const std::string& url, const std::string& headers,
            const std::string& error) {
            if (!error.empty() || url.empty()) {
                brls::sync([this, alive, generation, error] {
                    if (!*alive || generation != this->generation) return;
                    this->spinner->setVisibility(brls::Visibility::GONE);
                    this->errorLabel->setText(
                        error.empty() ? "cloud/image/error"_i18n : error);
                    this->errorLabel->setVisibility(brls::Visibility::VISIBLE);
                });
                return;
            }
            // The download url needs the provider's cookie; fetch the bytes
            // ourselves (ImageHelper cannot attach custom headers). Run on
            // cpr's worker pool: bare detached threads crash on the Switch.
            cpr::async([this, alive, generation, url, headers] {
                nxkit::HttpResult result;
                try {
                    if (this->provider->kind() == "baidu") {
                        result.body = fetchBaiduImage(url, headers,
                                                      result.error);
                        result.ok = result.error.empty();
                    } else {
                        nxkit::HttpClient client;
                        client.setHeaderBlock(headers);
                        client.setTimeout(30000);
                        result = client.get(url);
                    }
                } catch (const std::exception& e) {
                    result.ok = false;
                    result.error = e.what();
                }
                brls::sync([this, alive, generation, result] {
                    if (!*alive || generation != this->generation) return;
                    if (!result.ok || result.body.empty()) {
                        this->spinner->setVisibility(brls::Visibility::GONE);
                        this->errorLabel->setText(
                            result.error.empty() ? "cloud/image/error"_i18n
                                                 : result.error);
                        this->errorLabel->setVisibility(brls::Visibility::VISIBLE);
                        return;
                    }
                    this->image->setImageFromMem(
                        (unsigned char*)result.body.data(),
                        (int)result.body.size());
                    this->spinner->setVisibility(brls::Visibility::GONE);
                    this->counterLabel->setText(
                        std::to_string(this->index + 1) + " / " +
                        std::to_string(this->images.size()));
                    this->counterLabel->setVisibility(brls::Visibility::VISIBLE);
                });
            });
        });
}

}  // namespace cloud
