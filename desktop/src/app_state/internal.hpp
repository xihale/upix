// app_state/internal.hpp — shared internal declarations for AppState domain TUs.
#pragma once

#include "app_state.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace upix::gui {

struct AppState::HostWorker {
    std::jthread thread;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    std::atomic<bool> stopping{false};
    std::atomic<int> task_pct{-1};
    std::mutex poll_mtx;
    std::condition_variable_any poll_cv;
    bool poll_dirty = false;
    std::mutex pending_mtx;
    std::deque<upix::PendingApproval> pending_queue;
    upix::Coordinator coordinator;

    void notify();
    ~HostWorker();
};

// Host activity log retention cap. The log lives in the Snapshot (copied on
// every render) and every retained line is laid out each frame, so it must not
// grow without bound during a long host session.
inline constexpr std::size_t kMaxHostLogLines = 512;

namespace detail {

struct MachinePrefs {
    bool gpu = true;
    int gpu_id = -1;
    int tile_size = 0;
    bool dark_mode = true;
    bool reduce_motion = false;
    std::string language = "auto";
    std::string model_source = "";
    int host_port = 9527;
    int daemon_idle_secs = 300;
};

struct PrefsData {
    static constexpr int kCurrentSchemaVersion = 2;

    int schema_version = kCurrentSchemaVersion;
    std::string active_preset_id;
    WorkflowSettings workflow;
    MachinePrefs machine;
    std::vector<WorkflowPreset> custom_presets;
};

std::vector<WorkflowPreset> builtinWorkflowPresets();
WorkflowSettings sanitizeWorkflowSettings(WorkflowSettings s);
WorkflowSettings extractWorkflowSettings(const Snapshot& snap);
void applyWorkflowSettingsToSnapshot(Snapshot& snap, const WorkflowSettings& s);

bool isSupportedImage(const std::filesystem::path& p);
bool shouldSkipUpixDir(const std::filesystem::path& p);
std::vector<std::string> gatherSupportedImagesInDir(const std::filesystem::path& root, bool recursive);

std::string formatBytes(std::uint64_t bytes);
std::string uniqueOutputPath(const std::string& candidate, std::unordered_set<std::string>& reserved);

std::vector<ModelFamily> buildGroups(const std::vector<ModelItem>& list, bool remote,
                                     std::unordered_set<std::string>& seen);

std::string formatHostLog(const char* tag, const std::string& msg);
void appendHostLog(HostState& host, std::string line);
void writePrefsToDisk(const PrefsData& data, const std::string& path);
std::vector<TrustedDeviceItem> trustedItemsFromInfos(
    const std::vector<upix::TrustedDeviceInfo>& infos, bool online);
std::vector<TrustedDeviceItem> loadTrustedDevicesFromDisk();

} // namespace detail
} // namespace upix::gui
