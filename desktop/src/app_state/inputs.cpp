#include "app_state/internal.hpp"
#include "i18n.hpp"
#include "utils/animated_image.hpp"
#include "utils/image.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace upix::gui {

namespace fs = std::filesystem;

namespace detail {

bool isSupportedImage(const fs::path& p) {
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp" || ext == ".gif" || ext == ".avif" ||
           ext == ".tif" || ext == ".tiff" || ext == ".bmp";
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

struct PathScanResult {
    std::vector<InputItem> items;
    int skipped = 0;
    bool emptyDir = false;
};

PathScanResult scanPathsForInputs(const std::vector<std::string>& paths, bool recursive) {
    PathScanResult res;
    std::unordered_set<std::string> batchSeen;
    for (const auto& raw : paths) {
        fs::path p(raw);
        std::error_code ec;
        if (!fs::exists(p, ec)) {
            ++res.skipped;
            continue;
        }
        bool is_dir = fs::is_directory(p, ec);
        if (!is_dir && !isSupportedImage(p)) {
            ++res.skipped;
            continue;
        }
        std::string clean = fs::weakly_canonical(p, ec).string();
        if (clean.empty()) clean = p.lexically_normal().string();
        if (!batchSeen.insert(clean).second) continue;

        InputItem item;
        item.path = clean;
        item.name = p.filename().string();
        if (item.name.empty()) item.name = clean;
        item.is_dir = is_dir;
        if (is_dir) {
            item.batch_root = clean;
            const int cnt = static_cast<int>(gatherSupportedImagesInDir(p, recursive).size());
            if (cnt == 0) {
                res.emptyDir = true;
                continue;
            }
            item.count = cnt;
            item.status_text = upix::i18n::fmt(upix::i18n::Key::StatusImageCountFmt, cnt);
        } else {
            item.status_text = upix::i18n::tr(upix::i18n::Key::StatusPending);
            std::string ext = p.extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
            if (ext == ".gif" || ext == ".webp") {
                if (auto rawBytes = upix::Image::load_raw(clean)) {
                    const upix::AnimationInfo anim = upix::probe_animation(ext, *rawBytes);
                    if (anim.width > 0 && anim.height > 0) {
                        item.width = anim.width;
                        item.height = anim.height;
                    }
                    if (anim.is_animated) {
                        item.is_animated = true;
                        item.frame_count = anim.frame_count;
                    }
                }
            }
        }
        res.items.push_back(std::move(item));
    }
    return res;
}

} // namespace detail

void AppState::addPaths(const std::vector<std::string>& paths) {
    bool rec = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) {
            assignNotice(upix::i18n::tr(upix::i18n::Key::NoticeJobRunning), NoticeSeverity::Warning);
            publishLocked();
            return;
        }
        rec = snap_.recursive;
    }

    detail::PathScanResult scanned = detail::scanPathsForInputs(paths, rec);

    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) {
        assignNotice(upix::i18n::tr(upix::i18n::Key::NoticeJobRunning), NoticeSeverity::Warning);
        publishLocked();
        return;
    }
    input_paths_.reserve(input_paths_.size() + scanned.items.size());
    const std::size_t needed = snap_.inputs.size() + scanned.items.size();
    if (needed > snap_.inputs.capacity()) {
        snap_.inputs.reserve(std::max(snap_.inputs.capacity() * 2, needed));
    }

    for (auto& item : scanned.items) {
        if (!input_paths_.insert(item.path).second) continue;
        item.id = next_input_id_++;
        snap_.inputs.push_back(std::move(item));
    }
    snap_.job = JobState{};
    if (!snap_.inputs.empty()) {
        snap_.active_input = std::clamp(snap_.active_input, 0, static_cast<int>(snap_.inputs.size()) - 1);
    } else {
        snap_.active_input = 0;
    }
    if (scanned.skipped > 0) {
        assignNotice(upix::i18n::fmt(upix::i18n::Key::NoticeIgnoredFilesFmt, scanned.skipped),
                     NoticeSeverity::Warning);
    } else if (scanned.emptyDir) {
        assignNotice(upix::i18n::tr(upix::i18n::Key::NoticeNoImagesInDir), NoticeSeverity::Warning);
    }
    publishLocked();
}

void AppState::addPathsAsync(const std::vector<std::string>& paths) {
    if (paths.empty()) return;
    bool rec = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) {
            assignNotice(upix::i18n::tr(upix::i18n::Key::NoticeJobRunning), NoticeSeverity::Warning);
            publishLocked();
            return;
        }
        rec = snap_.recursive;
    }
    spawnWorker([this, paths, rec](std::shared_ptr<std::atomic<bool>> alive) {
        detail::PathScanResult scanned = detail::scanPathsForInputs(paths, rec);
        if (!alive->load(std::memory_order_acquire)) return;

        constexpr std::size_t kBatchSize = 64;
        const std::size_t total = scanned.items.size();
        if (total == 0) {
            if (scanned.skipped > 0 || scanned.emptyDir) {
                post([this, skipped = scanned.skipped, emptyDir = scanned.emptyDir]() {
                    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
                    if (skipped > 0) {
                        assignNotice(upix::i18n::fmt(upix::i18n::Key::NoticeIgnoredFilesFmt, skipped),
                                     NoticeSeverity::Warning);
                    } else if (emptyDir) {
                        assignNotice(upix::i18n::tr(upix::i18n::Key::NoticeNoImagesInDir),
                                     NoticeSeverity::Warning);
                    }
                });
            }
            return;
        }

        for (std::size_t offset = 0; offset < total; offset += kBatchSize) {
            if (!alive->load(std::memory_order_acquire)) return;
            const std::size_t end = std::min(total, offset + kBatchSize);
            const bool isLast = (end == total);
            std::vector<InputItem> chunk;
            chunk.reserve(end - offset);
            for (std::size_t i = offset; i < end; ++i) {
                chunk.push_back(std::move(scanned.items[i]));
            }
            const int skipped = isLast ? scanned.skipped : 0;
            const bool emptyDir = isLast ? scanned.emptyDir : false;
            post([this, chunk = std::move(chunk), skipped, emptyDir]() mutable {
                if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) {
                    assignNotice(upix::i18n::tr(upix::i18n::Key::NoticeJobRunning), NoticeSeverity::Warning);
                    return;
                }
                input_paths_.reserve(input_paths_.size() + chunk.size());
                const std::size_t needed = snap_.inputs.size() + chunk.size();
                if (needed > snap_.inputs.capacity()) {
                    snap_.inputs.reserve(std::max(snap_.inputs.capacity() * 2, needed));
                }
                for (auto& item : chunk) {
                    if (!input_paths_.insert(item.path).second) continue;
                    item.id = next_input_id_++;
                    snap_.inputs.push_back(std::move(item));
                }
                snap_.job = JobState{};
                if (!snap_.inputs.empty()) {
                    snap_.active_input = std::clamp(snap_.active_input, 0, static_cast<int>(snap_.inputs.size()) - 1);
                } else {
                    snap_.active_input = 0;
                }
                if (skipped > 0) {
                    assignNotice(upix::i18n::fmt(upix::i18n::Key::NoticeIgnoredFilesFmt, skipped),
                                 NoticeSeverity::Warning);
                } else if (emptyDir) {
                    assignNotice(upix::i18n::tr(upix::i18n::Key::NoticeNoImagesInDir),
                                 NoticeSeverity::Warning);
                }
            });
        }
    });
}

void AppState::addFolder(const std::string& path, bool recursive) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
        snap_.recursive = recursive;
        publishLocked();
    }
    addPaths({path});
}

void AppState::addFolderAsync(const std::string& path, bool recursive) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
        snap_.recursive = recursive;
        publishLocked();
    }
    addPathsAsync({path});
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
    input_paths_.clear();
    snap_.active_input = 0;
    snap_.job = JobState{};
    publishLocked();
}

void AppState::removeInput(const std::string& path) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    snap_.inputs.erase(
        std::remove_if(snap_.inputs.begin(), snap_.inputs.end(),
                       [&](const InputItem& i) { return i.path == path; }),
        snap_.inputs.end());
    input_paths_.erase(path);
    if (snap_.inputs.empty()) {
        snap_.active_input = 0;
        snap_.job = JobState{};
    } else {
        snap_.active_input = std::clamp(snap_.active_input, 0, static_cast<int>(snap_.inputs.size()) - 1);
        if (snap_.job.phase == JobPhase::PartialFailure) {
            std::size_t remDone = 0;
            std::size_t remFail = 0;
            for (const auto& inp : snap_.inputs) {
                if (inp.status_kind == 2) ++remDone;
                else if (inp.status_kind == 3) ++remFail;
            }
            if (remFail == 0) {
                snap_.job.phase = (remDone > 0) ? JobPhase::Done : JobPhase::Idle;
                snap_.job.message = (remDone > 0) ? upix::i18n::tr(upix::i18n::Key::StatusDone) : "";
                snap_.job.diag_detail.clear();
            } else {
                snap_.job.message = upix::i18n::fmt(upix::i18n::Key::JobPartialFailureSummaryFmt, remDone, remFail);
            }
        }
    }
    publishLocked();
}

void AppState::setActiveInput(int idx) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.inputs.empty()) {
        snap_.active_input = 0;
    } else {
        snap_.active_input = std::clamp(idx, 0, static_cast<int>(snap_.inputs.size()) - 1);
    }
    publishLocked();
}

} // namespace upix::gui
