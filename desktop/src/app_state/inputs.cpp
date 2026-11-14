#include "app_state/internal.hpp"
#include "i18n.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

namespace upix::gui {

namespace fs = std::filesystem;

namespace detail {

bool isSupportedImage(const fs::path& p) {
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp" || ext == ".avif";
}

bool shouldSkipUpixDir(const fs::path& p) {
    std::string name = p.filename().string();
    return name.rfind("upix_", 0) == 0;
}

std::vector<std::string> gatherSupportedImagesInDir(const fs::path& root, bool recursive) {
    std::vector<std::string> out;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(
             root, fs::directory_options::skip_permission_denied, ec),
         end;
         it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        std::error_code stEc;
        if (it->is_directory(stEc)) {
            if (!recursive || shouldSkipUpixDir(it->path())) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (!stEc && it->is_regular_file(stEc) && !stEc && isSupportedImage(it->path())) {
            out.push_back(it->path().string());
        }
    }
    return out;
}

} // namespace detail

void AppState::addPaths(const std::vector<std::string>& paths) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) {
        snap_.notice = upix::i18n::tr(upix::i18n::Key::NoticeJobRunning);
        snap_.notice_seq++;
        dirty_.store(true);
        return;
    }

    int skipped = 0;
    const bool rec = snap_.recursive;
    for (const auto& raw : paths) {
        fs::path p(raw);
        std::error_code ec;
        if (!fs::exists(p, ec)) {
            ++skipped;
            continue;
        }
        bool is_dir = fs::is_directory(p, ec);
        if (!is_dir && !detail::isSupportedImage(p)) {
            ++skipped;
            continue;
        }
        std::string clean = fs::weakly_canonical(p, ec).string();
        if (clean.empty()) clean = p.lexically_normal().string();
        bool dup = false;
        for (const auto& it : snap_.inputs) {
            if (it.path == clean) { dup = true; break; }
        }
        if (dup) continue;

        InputItem item;
        item.id = next_input_id_++;
        item.path = clean;
        item.name = p.filename().string();
        if (item.name.empty()) item.name = clean;
        item.is_dir = is_dir;
        if (is_dir) {
            item.batch_root = clean;
            const int cnt = static_cast<int>(detail::gatherSupportedImagesInDir(p, rec).size());
            if (cnt == 0) {
                snap_.notice = upix::i18n::tr(upix::i18n::Key::NoticeNoImagesInDir);
                snap_.notice_seq++;
                continue;
            }
            item.count = cnt;
            item.status_text = upix::i18n::fmt(upix::i18n::Key::StatusImageCountFmt, cnt);
        } else {
            item.status_text = upix::i18n::tr(upix::i18n::Key::StatusPending);
        }
        snap_.inputs.push_back(std::move(item));
    }
    snap_.job = JobState{};
    if (!snap_.inputs.empty()) {
        snap_.active_input = std::clamp(snap_.active_input, 0, static_cast<int>(snap_.inputs.size()) - 1);
    } else {
        snap_.active_input = 0;
    }
    if (skipped > 0) {
        snap_.notice = upix::i18n::fmt(upix::i18n::Key::NoticeIgnoredFilesFmt, skipped);
        snap_.notice_seq++;
    }
    dirty_.store(true);
}

void AppState::addFolder(const std::string& path, bool recursive) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
        snap_.recursive = recursive;
    }
    addPaths({path});
}

bool AppState::addFromClipboardText(const std::string& text) {
    if (text.empty()) return false;
    std::vector<std::string> candidates;
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        size_t start = 0;
        while (start < line.size() && (line[start] == ' ' || line[start] == '\t')) ++start;
        if (start > 0) line = line.substr(start);
        if (line.size() >= 2 && ((line.front() == '"' && line.back() == '"') ||
                                  (line.front() == '\'' && line.back() == '\''))) {
            line = line.substr(1, line.size() - 2);
        }
        if (line.rfind("file://", 0) == 0) {
            line = line.substr(7);
#ifdef _WIN32
            // Strip leading slash from file:///C:/... URIs on Windows.
            if (line.size() >= 3 && line[0] == '/' &&
                ((line[1] >= 'A' && line[1] <= 'Z') || (line[1] >= 'a' && line[1] <= 'z')) &&
                line[2] == ':') {
                line = line.substr(1);
            }
#endif
        }
        if (line.empty()) continue;
        std::error_code ec;
        if (fs::exists(line, ec)) candidates.push_back(line);
    }
    if (candidates.empty()) return false;
    const size_t before = snapshot().inputs.size();
    addPaths(candidates);
    return snapshot().inputs.size() > before;
}

bool AppState::addFromClipboardRgba(int width, int height, const std::uint8_t* rgba, std::size_t bytes) {
    if (width <= 0 || height <= 0 || !rgba) return false;
    const std::size_t expected = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4;
    if (bytes < expected) return false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return false;
    }

    std::error_code ec;
    fs::path dir = fs::temp_directory_path(ec) / "upix-clipboard";
    fs::create_directories(dir, ec);
    const auto ts = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    fs::path out = dir / ("clip-" + std::to_string(ts) + ".png");

    upix::Image img(width, height, 4);
    std::copy_n(rgba, expected, img.data());
    if (!img.save(out.string())) return false;
    addPaths({out.string()});
    return true;
}

void AppState::clearInputs() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    snap_.inputs.clear();
    snap_.active_input = 0;
    snap_.job = JobState{};
    dirty_.store(true);
}

void AppState::removeInput(const std::string& path) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    snap_.inputs.erase(
        std::remove_if(snap_.inputs.begin(), snap_.inputs.end(),
                       [&](const InputItem& i) { return i.path == path; }),
        snap_.inputs.end());
    if (snap_.inputs.empty()) {
        snap_.active_input = 0;
        snap_.job = JobState{};
    } else {
        snap_.active_input = std::clamp(snap_.active_input, 0, static_cast<int>(snap_.inputs.size()) - 1);
    }
    dirty_.store(true);
}

void AppState::setActiveInput(int idx) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.inputs.empty()) {
        snap_.active_input = 0;
    } else {
        snap_.active_input = std::clamp(idx, 0, static_cast<int>(snap_.inputs.size()) - 1);
    }
    dirty_.store(true);
}

} // namespace upix::gui
