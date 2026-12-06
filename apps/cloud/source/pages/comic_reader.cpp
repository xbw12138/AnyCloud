//
// cloud: full screen comic reader (CBZ / CBR, one picture per page).
//

#include "cloud/pages/comic_reader.hpp"

#include <algorithm>
#include <cstdlib>

#include <cpr/async.h>

#include "cloud/ui/loading_spinner.hpp"
#include "cloud/ui/progress_line.hpp"
#include "cloud/util/book_library.hpp"
#include "cloud/util/comic_book.hpp"
#include "nxkit/config.hpp"

using namespace brls::literals;

namespace cloud {

ComicReaderPage::ComicReaderPage(std::string path) : path(std::move(path)) {
    this->title = comicTitleOf(this->path);

    BookEntry entry;
    if (BookLibrary::instance().find(this->path, &entry)) {
        this->startPage = entry.page;
        if (!entry.title.empty()) this->title = entry.title;
    }

    this->buildUi();
    BookLibrary::instance().markOpened(this->path);

    // Archives are opened (and rar / 7z unpacked) on a worker: on a big volume
    // this can take a few seconds and must not freeze the interface.
    cpr::async([this, alive = this->alive, path = this->path] {
        std::shared_ptr<ComicBook> book = openComic(path);
        brls::sync([this, alive, book = std::move(book)] {
            if (!*alive) return;
            this->applyBook(std::move(book));
        });
    });
}

ComicReaderPage::~ComicReaderPage() {
    *this->alive = false;
    BookLibrary::instance().flush();
}

bool ComicReaderPage::rightToLeft() const {
    return nxkit::Config::instance().getBool("reader.comic_rtl", false);
}

void ComicReaderPage::buildUi() {
    this->setAxis(brls::Axis::COLUMN);
    this->setGrow(1);
    this->setBackgroundColor(nvgRGB(0, 0, 0));
    // Own the focus so the page reacts to the D-pad directly.
    this->setFocusable(true);
    this->setHideHighlight(true);

    this->image = new brls::Image();
    this->image->setGrow(1);
    this->image->setScalingType(
        nxkit::Config::instance().getBool("reader.comic_fill", false)
            ? brls::ImageScalingType::FILL
            : brls::ImageScalingType::FIT);
    this->image->setImageAlign(brls::ImageAlignment::CENTER);
    this->addView(this->image);

    brls::Box* top = new brls::Box(brls::Axis::ROW);
    top->setPositionType(brls::PositionType::ABSOLUTE);
    top->setPositionTop(14);
    top->setPositionLeft(26);
    top->setPositionRight(26);
    top->setAlignItems(brls::AlignItems::CENTER);
    top->setFocusable(false);
    this->addView(top);
    this->topBar = top;

    this->titleLabel = new brls::Label();
    this->titleLabel->setText(this->title);
    this->titleLabel->setFontSize(18);
    this->titleLabel->setTextColor(nvgRGBA(255, 255, 255, 210));
    this->titleLabel->setGrow(1);
    top->addView(this->titleLabel);

    this->counterLabel = new brls::Label();
    this->counterLabel->setFontSize(16);
    this->counterLabel->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
    this->counterLabel->setTextColor(nvgRGBA(255, 255, 255, 170));
    top->addView(this->counterLabel);

    this->hintLabel = new brls::Label();
    this->hintLabel->setFontSize(12);
    this->hintLabel->setTextColor(nvgRGBA(255, 255, 255, 110));
    this->hintLabel->setPositionType(brls::PositionType::ABSOLUTE);
    this->hintLabel->setPositionLeft(26);
    this->hintLabel->setPositionBottom(12);
    this->addView(this->hintLabel);

    this->progressLine = new ProgressLine();
    this->progressLine->setPositionType(brls::PositionType::ABSOLUTE);
    this->progressLine->setPositionLeft(0);
    this->progressLine->setPositionRight(0);
    this->progressLine->setPositionBottom(0);
    this->progressLine->setHeight(3);
    this->addView(this->progressLine);

    this->spinner = new LoadingSpinner();
    this->spinner->setCaption("cloud/comic/opening"_i18n);
    this->spinner->setPositionType(brls::PositionType::ABSOLUTE);
    this->spinner->setPositionLeftPercentage(50);
    this->spinner->setPositionTopPercentage(50);
    this->spinner->setTranslationX(-42);
    this->spinner->setTranslationY(-42);
    this->addView(this->spinner);

    this->errorLabel = new brls::Label();
    this->errorLabel->setFontSize(18);
    this->errorLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    this->errorLabel->setTextColor(nvgRGBA(255, 255, 255, 200));
    this->errorLabel->setPositionType(brls::PositionType::ABSOLUTE);
    this->errorLabel->setPositionLeft(64);
    this->errorLabel->setPositionRight(64);
    this->errorLabel->setPositionTopPercentage(50);
    this->errorLabel->setVisibility(brls::Visibility::GONE);
    this->addView(this->errorLabel);

    this->registerAction(
        "cloud/comic/prev"_i18n, brls::BUTTON_LB,
        [this](brls::View*) -> bool {
            this->turn(this->rightToLeft() ? 1 : -1);
            return true;
        });
    this->registerAction(
        "cloud/comic/next"_i18n, brls::BUTTON_RB,
        [this](brls::View*) -> bool {
            this->turn(this->rightToLeft() ? -1 : 1);
            return true;
        });
    // Manga volumes read right to left: the direction preference decides which
    // way the D-pad walks through the pages.
    this->registerAction(
        "", brls::BUTTON_NAV_LEFT,
        [this](brls::View*) -> bool {
            this->turn(this->rightToLeft() ? 1 : -1);
            return true;
        },
        true, true);
    this->registerAction(
        "", brls::BUTTON_NAV_RIGHT,
        [this](brls::View*) -> bool {
            this->turn(this->rightToLeft() ? -1 : 1);
            return true;
        },
        true, true);
    this->registerAction(
        "", brls::BUTTON_NAV_UP,
        [this](brls::View*) -> bool {
            this->turn(-1);
            return true;
        },
        true, true);
    this->registerAction(
        "", brls::BUTTON_NAV_DOWN,
        [this](brls::View*) -> bool {
            this->turn(1);
            return true;
        },
        true, true);
    this->registerAction(
        "cloud/comic/jump"_i18n, brls::BUTTON_A,
        [this](brls::View*) -> bool {
            this->jumpToPage();
            return true;
        });
    this->registerAction(
        "cloud/comic/direction"_i18n, brls::BUTTON_Y,
        [this](brls::View*) -> bool {
            this->toggleDirection();
            return true;
        });
    this->registerAction(
        "cloud/comic/fit"_i18n, brls::BUTTON_X,
        [this](brls::View*) -> bool {
            this->toggleFit();
            return true;
        });
    this->registerAction(
        "", brls::BUTTON_B,
        [](brls::View*) -> bool {
            brls::Application::popActivity();
            return true;
        },
        true);
}

void ComicReaderPage::applyBook(std::shared_ptr<ComicBook> book) {
    if (!book || !book->ok) {
        this->showError(book && !book->error.empty() ? book->error
                                                     : "cloud/comic/failed"_i18n);
        return;
    }
    this->book = std::move(book);

    const int count = (int)this->book->pages.size();
    this->pageIndex = std::min(std::max(this->startPage, 0), count - 1);
    this->showPage(this->pageIndex);
}

void ComicReaderPage::showError(const std::string& message) {
    this->spinner->setVisibility(brls::Visibility::GONE);
    this->image->clear();
    this->errorLabel->setText(message);
    this->errorLabel->setVisibility(brls::Visibility::VISIBLE);
}

void ComicReaderPage::updateOverlay() {
    if (!this->book) return;
    const int count = (int)this->book->pages.size();
    this->counterLabel->setText(brls::getStr("cloud/comic/counter",
                                             this->pageIndex + 1, count));
    this->hintLabel->setText(
        brls::getStr("cloud/comic/hint",
                     this->rightToLeft() ? "cloud/comic/rtl"_i18n
                                         : "cloud/comic/ltr"_i18n));
    this->progressLine->setProgress(count > 1
                                        ? (float)this->pageIndex / (count - 1)
                                        : 1.0f);
}

void ComicReaderPage::showPage(int index) {
    if (!this->book || this->book->pages.empty()) return;
    const int count = (int)this->book->pages.size();
    index = std::min(std::max(index, 0), count - 1);

    this->pageIndex = index;
    const int generation = ++this->generation;
    this->spinner->setVisibility(brls::Visibility::VISIBLE);
    this->errorLabel->setVisibility(brls::Visibility::GONE);
    this->updateOverlay();

    BookLibrary::instance().updateProgress(this->path,
                                           (index + 1.0) / count, -1, index,
                                           count);

    auto book = this->book;
    cpr::async([this, alive = this->alive, generation, book, index] {
        std::string bytes;
        const bool ok = readComicPage(*book, (size_t)index, &bytes);
        brls::sync([this, alive, generation, index,
                    bytes = std::move(bytes), ok]() mutable {
            if (!*alive || generation != this->generation) return;
            if (!ok || bytes.empty()) {
                this->showError(brls::getStr("cloud/comic/page_failed",
                                             index + 1));
                return;
            }
            this->image->setImageFromMem((unsigned char*)bytes.data(),
                                         (int)bytes.size());
            this->spinner->setVisibility(brls::Visibility::GONE);
            this->errorLabel->setVisibility(brls::Visibility::GONE);
        });
    });
}

void ComicReaderPage::turn(int delta) {
    if (!this->book || delta == 0) return;
    const int count = (int)this->book->pages.size();
    const int next = this->pageIndex + delta;
    if (next < 0 || next >= count) return;
    this->showPage(next);
}

void ComicReaderPage::jumpToPage() {
    if (!this->book) return;
    brls::Application::getImeManager()->openForText(
        [this, alive = this->alive](std::string text) {
            if (!*alive || text.empty()) return;
            const int page = atoi(text.c_str());
            if (page <= 0) return;
            this->showPage(page - 1);
        },
        "cloud/comic/jump"_i18n, "", 5);
}

void ComicReaderPage::toggleDirection() {
    const bool next = !this->rightToLeft();
    nxkit::Config::instance().setBool("reader.comic_rtl", next);
    nxkit::Config::instance().save();
    this->updateOverlay();
}

void ComicReaderPage::toggleFit() {
    const bool fill = !nxkit::Config::instance().getBool("reader.comic_fill", false);
    nxkit::Config::instance().setBool("reader.comic_fill", fill);
    nxkit::Config::instance().save();
    this->image->setScalingType(fill ? brls::ImageScalingType::FILL
                                     : brls::ImageScalingType::FIT);
}

}  // namespace cloud
