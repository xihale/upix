#include "app/clipboard_codec.hpp"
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
    return name.starts_with("upix_");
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

std::vector<std::string> extractClipboardCandidatePaths(const std::string& text) {
    std::vector<std::string> candidates;
    if (text.empty()) return candidates;
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        size_t start = 0;
        while (start < line.size() && (line[start] == ' ' || line[start] == '\t'))
            ++start;
        if (start > 0) line = line.substr(start);
        if (line.size() >= 2 &&
            ((line.front() == '"' && line.back() == '"') || (line.front() == '\'' && line.back() == '\''))) {
            line = line.substr(1, line.size() - 2);
        }
        if (line.starts_with("file://")) {
            line = line.substr(7);
#ifdef _WIN32
            // Strip leading slash from file:///C:/... URIs on Windows.
            if (line.size() >= 3 && line[0] == '/' &&
                ((line[1] >= 'A' && line[1] <= 'Z') || (line[1] >= 'a' && line[1] <= 'z')) && line[2] == ':') {
                line = line.substr(1);
            }
#endif
        }
        if (line.empty()) continue;
        std::error_code ec;
        if (fs::exists(line, ec)) candidates.push_back(line);
    }
    return candidates;
}

} // namespace detail

bool AppState::isJobBusy() const {
    return snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling;
}

std::optional<bool> AppState::beginPathAdd() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (isJobBusy()) {
        assignNotice(upix::i18n::tr(upix::i18n::Key::NoticeJobRunning), NoticeSeverity::Warning);
        publishLocked();
        return std::nullopt;
    }
    return snap_.recursive;
}

bool AppState::prepareFolderAdd(bool recursive) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (isJobBusy()) return false;
    snap_.recursive = recursive;
    publishLocked();
    return true;
}

void AppState::assignScanNotice(int skipped, bool emptyDir) {
    if (skipped > 0) {
        assignNotice(upix::i18n::fmt(upix::i18n::Key::NoticeIgnoredFilesFmt, skipped), NoticeSeverity::Warning);
    } else if (emptyDir) {
        assignNotice(upix::i18n::tr(upix::i18n::Key::NoticeNoImagesInDir), NoticeSeverity::Warning);
    }
}

void AppState::mergeScannedItems(std::vector<InputItem>& items, int skipped, bool emptyDir) {
    if (isJobBusy()) {
        assignNotice(upix::i18n::tr(upix::i18n::Key::NoticeJobRunning), NoticeSeverity::Warning);
        return;
    }
    input_paths_.reserve(input_paths_.size() + items.size());
    std::vector<std::shared_ptr<const InputItem>>* inputsVec = nullptr;

    for (auto& item : items) {
        if (!input_paths_.insert(item.path).second) continue;
        if (!inputsVec) {
            inputsVec = &detail::cowMutateInputsVec(snap_.inputs);
            const std::size_t needed = inputsVec->size() + items.size();
            if (needed > inputsVec->capacity()) {
                inputsVec->reserve(std::max(inputsVec->capacity() * 2, needed));
            }
        }
        item.id = next_input_id_++;
        if (item.status_kind == 2 && !item.skipped) ++snap_.done_count;
        if (item.status_kind == 3) ++snap_.failed_count;
        if (!item.batch_root.empty()) {
            ++batch_root_count_;
            snap_.has_batch_root = true;
        }
        inputsVec->push_back(detail::makeInputItem(std::move(item)));
    }
    resetJobState(false);
    if (!snap_.inputs.empty()) {
        snap_.active_input = std::clamp(snap_.active_input, 0, static_cast<int>(snap_.inputs.size()) - 1);
    } else {
        snap_.active_input = 0;
    }
    assignScanNotice(skipped, emptyDir);
}

void AppState::addPaths(const std::vector<std::string>& paths) {
    const auto rec = beginPathAdd();
    if (!rec) return;

    detail::PathScanResult scanned = detail::scanPathsForInputs(paths, *rec);

    std::lock_guard<std::mutex> lk(mtx_);
    mergeScannedItems(scanned.items, scanned.skipped, scanned.emptyDir);
    publishLocked();
}

void AppState::addPathsAsync(const std::vector<std::string>& paths) {
    if (paths.empty()) return;
    const auto rec = beginPathAdd();
    if (!rec) return;
    spawnWorker([this, paths, rec = *rec](std::shared_ptr<std::atomic<bool>> alive) {
        detail::PathScanResult scanned = detail::scanPathsForInputs(paths, rec);
        if (!alive->load(std::memory_order_acquire)) return;

        constexpr std::size_t kBatchSize = 64;
        const std::size_t total = scanned.items.size();
        if (total == 0) {
            if (scanned.skipped > 0 || scanned.emptyDir) {
                post([this, skipped = scanned.skipped, emptyDir = scanned.emptyDir]() {
                    if (isJobBusy()) return;
                    assignScanNotice(skipped, emptyDir);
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
                mergeScannedItems(chunk, skipped, emptyDir);
            });
        }
    });
}

void AppState::addFolder(const std::string& path, bool recursive) {
    if (!prepareFolderAdd(recursive)) return;
    addPaths({path});
}

void AppState::addFolderAsync(const std::string& path, bool recursive) {
    if (!prepareFolderAdd(recursive)) return;
    addPathsAsync({path});
}

bool AppState::addFromClipboardText(const std::string& text) {
    auto candidates = detail::extractClipboardCandidatePaths(text);
    if (candidates.empty()) return false;
    const size_t before = snapshotPtr()->inputs.size();
    addPaths(candidates);
    return snapshotPtr()->inputs.size() > before;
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
    const fs::path out = upix::app::makeUniqueClipboardFilePath(dir, ".png");

    upix::Image img(width, height, 4);
    std::copy_n(rgba, expected, img.data());
    if (!img.save(out.string())) return false;
    addPaths({out.string()});
    return true;
}

void AppState::pasteFromClipboardAsync(std::string text, std::vector<ClipboardImageBuffer> images,
                                       ClipboardBmpFallback bmpFallback) {
    const auto rec = beginPathAdd();
    if (!rec) return;

    if (text.empty() && images.empty()) {
        setNotice(upix::i18n::tr(upix::i18n::Key::NoticeClipboardEmpty), NoticeSeverity::Warning);
        return;
    }

    spawnWorker([this, text = std::move(text), images = std::move(images), bmpFallback = std::move(bmpFallback),
                 rec = *rec](std::shared_ptr<std::atomic<bool>> alive) mutable {
        // 1. Evaluate clipboard text paths first (matching text-to-image fallback order).
        auto candidates = detail::extractClipboardCandidatePaths(text);
        if (!alive->load(std::memory_order_acquire)) return;
        if (!candidates.empty()) {
            detail::PathScanResult scanned = detail::scanPathsForInputs(candidates, rec);
            if (!alive->load(std::memory_order_acquire)) return;
            const std::size_t total = scanned.items.size();
            if (total > 0) {
                constexpr std::size_t kBatchSize = 64;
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
                        mergeScannedItems(chunk, skipped, emptyDir);
                    });
                }
                return;
            }
        }

        // 2. Fallback to raw clipboard image bytes with zero PNG re-encoding for supported formats.
        if (!images.empty()) {
            std::error_code ec;
            const fs::path dir = fs::temp_directory_path(ec) / "upix-clipboard";
            for (const auto& imgBuf : images) {
                if (!alive->load(std::memory_order_acquire)) return;
                if (imgBuf.bytes.empty()) continue;

                std::optional<fs::path> writtenPath =
                    upix::app::writeRawClipboardImage(dir, imgBuf.format, imgBuf.bytes);
                if (!alive->load(std::memory_order_acquire)) return;

                if (!writtenPath && imgBuf.format == "bmp" && bmpFallback) {
                    auto decoded = bmpFallback(imgBuf.bytes);
                    if (!alive->load(std::memory_order_acquire)) return;
                    if (decoded && decoded->valid()) {
                        fs::create_directories(dir, ec);
                        if (!ec) {
                            const fs::path out = upix::app::makeUniqueClipboardFilePath(dir, ".png");
                            if (decoded->save(out).has_value()) {
                                writtenPath = out;
                            }
                        }
                    }
                }

                if (writtenPath) {
                    detail::PathScanResult scanned = detail::scanPathsForInputs({writtenPath->string()}, rec);
                    if (!alive->load(std::memory_order_acquire)) return;
                    if (!scanned.items.empty()) {
                        post(
                            [this, items = std::move(scanned.items)]() mutable { mergeScannedItems(items, 0, false); });
                        return;
                    }
                }
            }
        }

        // 3. Neither text nor image bytes yielded a valid input.
        if (!alive->load(std::memory_order_acquire)) return;
        post([this]() {
            if (isJobBusy()) {
                assignNotice(upix::i18n::tr(upix::i18n::Key::NoticeJobRunning), NoticeSeverity::Warning);
                return;
            }
            assignNotice(upix::i18n::tr(upix::i18n::Key::NoticeClipboardEmpty), NoticeSeverity::Warning);
        });
    });
}

void AppState::clearInputs() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    detail::cowClearInputs(snap_.inputs);
    input_paths_.clear();
    snap_.done_count = 0;
    snap_.failed_count = 0;
    batch_root_count_ = 0;
    snap_.has_batch_root = false;
    snap_.active_input = 0;
    resetJobState(false);
    publishLocked();
}

void AppState::removeInput(const std::string& path) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    const bool hasMatch =
        std::any_of(snap_.inputs.begin(), snap_.inputs.end(), [&](const InputItem& i) { return i.path == path; });
    if (hasMatch) {
        auto& vec = detail::cowMutateInputsVec(snap_.inputs);
        vec.erase(std::remove_if(vec.begin(), vec.end(),
                                 [&](const std::shared_ptr<const InputItem>& i) {
                                     if (i->path != path) return false;
                                     if (i->status_kind == 2 && !i->skipped && snap_.done_count > 0) --snap_.done_count;
                                     if (i->status_kind == 3 && snap_.failed_count > 0) --snap_.failed_count;
                                     if (!i->batch_root.empty() && batch_root_count_ > 0) --batch_root_count_;
                                     return true;
                                 }),
                  vec.end());
        snap_.has_batch_root = (batch_root_count_ > 0);
    }
    input_paths_.erase(path);
    if (snap_.inputs.empty()) {
        snap_.active_input = 0;
        resetJobState(false);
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
