#pragma once

#include "backend/folder_listing.hpp"
#include "ui/font_fallback.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tashdeb {

// The window behind the "..." button: goes through the folders and picks a program.
// Folders are read on another thread, and only what is on the screen is drawn.
class FileBrowser {
public:
    // The longest path it returns, with the zero at its end.
    static constexpr std::size_t kPathSize = 4096;

    explicit FileBrowser(FontFallback& fonts) : fonts_(fonts) {}

    // Shows the folder of `path`, or the working directory if there is none.
    void open(const std::string& path);
    // One frame. Returns the path of the program that was picked in it.
    [[nodiscard]] std::optional<std::string> draw();

    [[nodiscard]] bool is_open() const noexcept { return is_open_; }
    [[nodiscard]] bool is_loading() const noexcept { return loader_.is_loading(); }
    [[nodiscard]] const FolderListing& listing() const noexcept { return listing_; }
    // The highlighted entry, or null.
    [[nodiscard]] const FolderEntry* selected() const noexcept;

private:
    // A folder that was open, and what was highlighted in it.
    struct Visit {
        std::string folder;
        std::string selected;
    };

    void go_to(const std::string& path, std::string select = {});
    void go_up();
    [[nodiscard]] bool can_go(int steps) const noexcept;
    void go_through_history(int steps);  // -1 = back, 1 = forward
    void remember_selected();
    void load(const std::string& path, std::string select);
    void receive_visit();
    void forget();
    void receive_listing();
    void apply_filter();
    void select(std::size_t row);
    void handle_keys();
    void handle_letters();
    void jump_to(std::string_view letter);
    void draw_places();
    [[nodiscard]] bool draw_entries(float height);  // true after a double-click
    void draw_status() const;
    // Opens the highlighted folder, or returns the path of the highlighted program.
    [[nodiscard]] std::optional<std::string> confirm();

    static constexpr std::size_t kNone = static_cast<std::size_t>(-1);

    FontFallback& fonts_;
    FolderLoader loader_;
    FolderListing listing_;
    std::vector<std::size_t> rows_;  // the entries that match the filter
    std::size_t selected_ = kNone;   // index in rows_
    std::string select_next_;        // the name to highlight in the next listing
    std::array<char, 128> filter_{};
    bool is_searching_ = false;      // the filter field has the keyboard, not the list
    std::string typed_;              // the letters that were pressed one after the other
    float seconds_since_letter_ = 0;
    std::vector<Visit> history_;
    std::size_t position_ = 0;       // in history_, of the folder that is or will be shown
    bool is_new_visit_ = true;       // and not a step through the history
    int visit_ = 0;  // every folder has a filter field of its own, which starts empty
    float seconds_loading_ = 0;
    bool is_open_ = false;
    bool must_open_ = false;
    bool focus_filter_ = false;
    bool is_preselected_ = false;  // the first row, which nobody has chosen
    std::size_t page_rows_ = 1;    // how many fit in the list
    bool scroll_to_selected_ = false;
    bool path_too_long_ = false;
};

}  // namespace tashdeb
