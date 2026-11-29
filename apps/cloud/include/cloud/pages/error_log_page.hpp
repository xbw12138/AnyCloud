//
// cloud: error log viewer with explicit upload confirmation.
//

#pragma once

#include <borealis.hpp>

namespace cloud {

/// Shows the exact crash report that would be uploaded (version, privacy
/// notice and every error line), so the user can read it in full before
/// deciding whether to send it.
class ErrorLogPage : public brls::Activity {
public:
    brls::View* createContentView() override;

private:
    void showUploadConfirm();
    void upload();
    void setStatus(const std::string& text);

    brls::Label* status = nullptr;
    bool uploading = false;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
};

}  // namespace cloud
