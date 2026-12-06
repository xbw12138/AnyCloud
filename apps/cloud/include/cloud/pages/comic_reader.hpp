//
// cloud: full screen comic reader (CBZ / CBR, one picture per page).
//

#pragma once

#include <memory>
#include <string>

#include <borealis.hpp>

namespace cloud {

class ComicBook;
class LoadingSpinner;
class ProgressLine;

/// Reads a comic archive page by page: the cover is not kept, only the current
/// picture lives in GPU memory, and the position is written back to the
/// bookshelf so "continue reading" works from the shelf.
class ComicReaderPage : public brls::Box {
public:
    explicit ComicReaderPage(std::string path);
    ~ComicReaderPage() override;

    void showPage(int index);
    void turn(int delta);

private:
    void buildUi();
    void applyBook(std::shared_ptr<ComicBook> book);
    void showError(const std::string& message);
    void jumpToPage();
    void toggleDirection();
    void toggleFit();
    void updateOverlay();
    bool rightToLeft() const;

    std::string path;
    std::string title;
    std::shared_ptr<ComicBook> book;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    int pageIndex = 0;
    int generation = 0;
    int startPage = 0;

    brls::Image* image = nullptr;
    brls::Box* topBar = nullptr;
    brls::Label* titleLabel = nullptr;
    brls::Label* counterLabel = nullptr;
    brls::Label* hintLabel = nullptr;
    brls::Label* errorLabel = nullptr;
    LoadingSpinner* spinner = nullptr;
    ProgressLine* progressLine = nullptr;
};

}  // namespace cloud
