#include "coordinator.hpp"
#include "coordinator_internal.hpp"
#include "utils/logger.hpp"
#include "utils/network.hpp"
#include <cctype>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

namespace upix {

// ── Shared model library ops ────────────────────────────────────────────────

// Defense-in-depth: model names become filenames on the PC, so reject anything
// that could escape the models directory or hide as a dotfile.
static bool is_safe_model_name(const std::string& name) {
    if (name.empty() || name.size() >= 64) {
        return false;
    }
    if (name.front() == '.') {
        return false;
    }
    for (const char c : name) {
        const bool ok = std::isalnum(static_cast<unsigned char>(c)) ||
                        c == '_' || c == '-' || c == ' ';
        if (!ok) {
            return false;
        }
    }
    return true;
}

void Coordinator::handle_model_list(WorkerConnection& conn) {
    std::vector<ModelInfo> models;
    {
        std::lock_guard<std::mutex> lk(models_mutex_);
        auto scan = model_manager_.scan_models();
        if (!scan.has_value()) {
            LOG_ERROR("Coordinator", "Model list scan failed: " + scan.error().message);
        }
        models = model_manager_.available_models();
    }

    ModelListResponse list_resp{};
    list_resp.count = static_cast<uint32_t>(models.size());
    std::vector<uint8_t> payload(sizeof(list_resp) +
                                 models.size() * sizeof(ModelLibraryEntry));
    std::memcpy(payload.data(), &list_resp, sizeof(list_resp));
    size_t offset = sizeof(list_resp);
    for (const auto& m : models) {
        ModelLibraryEntry entry{};
        std::strncpy(entry.name, m.name.c_str(), sizeof(entry.name) - 1);
        entry.scale_factor = static_cast<uint32_t>(m.scale_factor);
        entry.total_size = static_cast<uint64_t>(m.total_size);
        std::memcpy(payload.data() + offset, &entry, sizeof(entry));
        offset += sizeof(entry);
    }
    if (!send_encrypted(conn, MessageType::MSG_MODEL_LIST_RESPONSE,
                        payload.data(), payload.size())) {
        LOG_ERROR("Coordinator", "Failed to send model list response");
        return;
    }
    LOG_INFO("Coordinator", "Sent model library list ({} models) to phone",
             models.size());
}

void Coordinator::handle_model_upload(WorkerConnection& conn,
                                      const MessageHeader& hdr,
                                      const std::vector<uint8_t>& payload) {
    (void)hdr;
    ModelOpResponse resp{};
    resp.success = 0;

    auto fail = [&](const std::string& message) {
        std::strncpy(resp.error, message.c_str(), sizeof(resp.error) - 1);
        (void)send_encrypted(conn, MessageType::MSG_MODEL_UPLOAD_RESPONSE,
                             &resp, sizeof(resp));
        LOG_ERROR("Coordinator", "Model upload rejected: " + message);
    };

    if (payload.size() < sizeof(ModelUploadRequest)) {
        fail("upload payload truncated");
        return;
    }
    ModelUploadRequest req{};
    std::memcpy(&req, payload.data(), sizeof(req));
    const std::string name = detail::bounded_string(req.name, sizeof(req.name));
    if (!is_safe_model_name(name)) {
        fail("invalid model name: " + name);
        return;
    }
    if (req.param_size == 0 || req.bin_size == 0 ||
        req.param_size > MAX_NETWORK_PAYLOAD || req.bin_size > MAX_NETWORK_PAYLOAD ||
        req.param_size + req.bin_size > MAX_NETWORK_PAYLOAD ||
        sizeof(req) + req.param_size + req.bin_size != payload.size()) {
        fail("invalid upload sizes");
        return;
    }

    const uint8_t* param_begin = payload.data() + sizeof(req);
    const uint8_t* bin_begin = param_begin + req.param_size;

    // Write flat into the models dir: <name>.param / <name>.bin → ModelManager
    // derives the model name from the file stem alone.
    const std::filesystem::path models_dir = model_manager_.models_directory();
    const std::filesystem::path param_path = models_dir / (name + ".param");
    const std::filesystem::path bin_path = models_dir / (name + ".bin");

    // Stage both files, then rename them into place. Truncation (full disk,
    // short write) and a crash can then never leave a half-written pair for the
    // scanner and the next inference to pick up. The whole install runs under
    // models_mutex_: it serializes two uploads of the same name (which would
    // otherwise interleave through the fixed staging names) and keeps readers
    // out of a file that is being replaced.
    const std::filesystem::path param_tmp = models_dir / (name + ".param.upix-upload");
    const std::filesystem::path bin_tmp = models_dir / (name + ".bin.upix-upload");
    // Backups of an already-installed pair. The two install renames below are
    // not atomic as a pair, so a failure after the first one would otherwise
    // leave a new .param next to an old .bin — a model that no longer loads,
    // with the working copy already destroyed. Staging the previous files
    // aside lets every failure path put them back. (The scanner matches the
    // .param/.bin extension exactly, so leftover .upix-* files are ignored.)
    const std::filesystem::path param_bak = models_dir / (name + ".param.upix-backup");
    const std::filesystem::path bin_bak = models_dir / (name + ".bin.upix-backup");
    // Refuse a destination that is not a regular file (a directory, fifo, ...):
    // installing over it would either fail halfway through the pair or move the
    // user's own entry aside as a "backup" — neither is ours to do. A symlink
    // to a regular file is fine: that is how a model name is pointed at another
    // copy. (Same rule the model downloader applies to its install.)
    auto inspect_destination = [&](const std::filesystem::path& path,
                                   bool& present) -> bool {
        std::error_code st_ec;
        const auto status = std::filesystem::symlink_status(path, st_ec);
        if (status.type() == std::filesystem::file_type::not_found &&
            (!st_ec || st_ec == std::errc::no_such_file_or_directory)) {
            present = false;
            return true;
        }
        if (st_ec) {
            return false;
        }
        present = true;
        if (status.type() == std::filesystem::file_type::regular) {
            return true;
        }
        if (status.type() == std::filesystem::file_type::symlink) {
            std::error_code target_ec;
            const auto target = std::filesystem::status(path, target_ec);
            return !target_ec &&
                   target.type() == std::filesystem::file_type::regular;
        }
        return false;
    };
    bool had_param = false;
    bool had_bin = false;
    if (!inspect_destination(param_path, had_param) ||
        !inspect_destination(bin_path, had_bin)) {
        fail("existing destination for " + name + " is not a regular file");
        return;
    }

    std::error_code write_ec;
    bool write_ok = false;
    {
        std::lock_guard<std::mutex> lk(models_mutex_);
        bool saved_param = false;
        bool saved_bin = false;
        bool installed_param = false;
        bool installed_bin = false;

        write_ok = detail::write_file(param_tmp, param_begin, req.param_size) &&
                   detail::write_file(bin_tmp, bin_begin, req.bin_size);
        if (write_ok && had_param) {
            std::filesystem::rename(param_path, param_bak, write_ec);
            saved_param = !write_ec;
            write_ok = saved_param;
        }
        if (write_ok && had_bin) {
            std::filesystem::rename(bin_path, bin_bak, write_ec);
            saved_bin = !write_ec;
            write_ok = saved_bin;
        }
        if (write_ok) {
            std::filesystem::rename(param_tmp, param_path, write_ec);
            installed_param = !write_ec;
            write_ok = installed_param;
        }
        if (write_ok) {
            std::filesystem::rename(bin_tmp, bin_path, write_ec);
            installed_bin = !write_ec;
            write_ok = installed_bin;
        }

        std::error_code rm_ec;
        if (write_ok) {
            if (saved_param) std::filesystem::remove(param_bak, rm_ec);
            if (saved_bin) std::filesystem::remove(bin_bak, rm_ec);
            // Rescan so the new model is immediately usable and visible to lists.
            (void)model_manager_.scan_models();
        } else {
            // Roll back: drop only what THIS attempt installed, then restore
            // only what it actually moved aside — a stale backup left by an
            // earlier crash must never overwrite a still-good installed file.
            if (installed_param) std::filesystem::remove(param_path, rm_ec);
            if (installed_bin) std::filesystem::remove(bin_path, rm_ec);
            std::filesystem::remove(param_tmp, rm_ec);
            std::filesystem::remove(bin_tmp, rm_ec);
            if (saved_param) std::filesystem::rename(param_bak, param_path, rm_ec);
            if (saved_bin) std::filesystem::rename(bin_bak, bin_path, rm_ec);
            (void)model_manager_.scan_models();
        }
    }
    if (!write_ok) {
        fail("failed to write model files: " +
             (write_ec ? write_ec.message() : std::string("short write")));
        return;
    }
    resp.success = 1;
    if (!send_encrypted(conn, MessageType::MSG_MODEL_UPLOAD_RESPONSE,
                        &resp, sizeof(resp))) {
        LOG_ERROR("Coordinator", "Failed to send upload ack for " + name);
        return;
    }
    LOG_INFO("Coordinator", "Model uploaded from phone: " + name + " (" +
             detail::format_bytes(req.param_size + req.bin_size) + ")");
}

void Coordinator::handle_model_download(WorkerConnection& conn,
                                        const MessageHeader& hdr,
                                        const std::vector<uint8_t>& payload) {
    (void)hdr;
    ModelDownloadResponse resp{};

    auto fail = [&](const std::string& message) {
        resp.success = 0;
        resp.scale_factor = 0;
        resp.total_size = 0;
        resp.param_size = 0;
        resp.bin_size = 0;
        std::strncpy(resp.error, message.c_str(), sizeof(resp.error) - 1);
        (void)send_encrypted(conn, MessageType::MSG_MODEL_DOWNLOAD_RESPONSE,
                             &resp, sizeof(resp));
        LOG_ERROR("Coordinator", "Model download failed: " + message);
    };

    if (payload.size() < sizeof(ModelDownloadRequest)) {
        fail("download request truncated");
        return;
    }
    ModelDownloadRequest req{};
    std::memcpy(&req, payload.data(), sizeof(req));
    const std::string name = detail::bounded_string(req.name, sizeof(req.name));

    std::optional<ModelInfo> model;
    {
        std::lock_guard<std::mutex> lk(models_mutex_);
        auto scan = model_manager_.scan_models();
        if (!scan.has_value()) {
            fail("model scan failed: " + scan.error().message);
            return;
        }
        model = model_manager_.get_model(name);
    }
    if (!model.has_value()) {
        fail("model not found: " + name);
        return;
    }

    std::error_code ec;
    const uint64_t param_size =
        static_cast<uint64_t>(std::filesystem::file_size(model->param_path, ec));
    if (ec) {
        fail("cannot stat param file");
        return;
    }
    const uint64_t bin_size =
        static_cast<uint64_t>(std::filesystem::file_size(model->bin_path, ec));
    if (ec) {
        fail("cannot stat bin file");
        return;
    }
    // The reply is ONE encrypted frame: its wire length is the plaintext
    // (response struct + both files) plus the seal overhead, and the receiver
    // rejects any frame whose payload_length exceeds MAX_NETWORK_PAYLOAD. Cap
    // by what actually fits on the wire so an oversized model fails with a
    // clear message here instead of an opaque disconnect on the phone.
    constexpr uint64_t kSealOverhead = 24 + 16;  // secretbox nonce + MAC
    const uint64_t max_transfer_bytes =
        MAX_NETWORK_PAYLOAD - sizeof(ModelDownloadResponse) - kSealOverhead;
    if (param_size + bin_size > max_transfer_bytes) {
        fail("model too large for the single-frame transfer limit (" +
             detail::format_bytes(param_size + bin_size) + " > " +
             detail::format_bytes(max_transfer_bytes) + ")");
        return;
    }

    std::vector<uint8_t> param_bytes(static_cast<size_t>(param_size));
    std::vector<uint8_t> bin_bytes(static_cast<size_t>(bin_size));
    try {
        std::ifstream param_file(model->param_path, std::ios::binary);
        if (!param_file.read(reinterpret_cast<char*>(param_bytes.data()),
                             static_cast<std::streamsize>(param_size))) {
            fail("failed to read param file");
            return;
        }
        std::ifstream bin_file(model->bin_path, std::ios::binary);
        if (!bin_file.read(reinterpret_cast<char*>(bin_bytes.data()),
                           static_cast<std::streamsize>(bin_size))) {
            fail("failed to read bin file");
            return;
        }
    } catch (const std::exception& e) {
        fail(std::string("read failed: ") + e.what());
        return;
    }

    resp.success = 1;
    std::strncpy(resp.error, "", sizeof(resp.error) - 1);
    resp.scale_factor = static_cast<uint32_t>(model->scale_factor);
    resp.total_size = param_size + bin_size;
    resp.param_size = param_size;
    resp.bin_size = bin_size;

    std::vector<uint8_t> out(sizeof(resp) + param_bytes.size() + bin_bytes.size());
    std::memcpy(out.data(), &resp, sizeof(resp));
    std::memcpy(out.data() + sizeof(resp), param_bytes.data(), param_bytes.size());
    std::memcpy(out.data() + sizeof(resp) + param_bytes.size(),
                bin_bytes.data(), bin_bytes.size());

    if (!send_encrypted(conn, MessageType::MSG_MODEL_DOWNLOAD_RESPONSE,
                        out.data(), out.size())) {
        LOG_ERROR("Coordinator", "Failed to send model download response for " + name);
        return;
    }
    LOG_INFO("Coordinator", "Model sent to phone: " + name + " (" +
             detail::format_bytes(param_size + bin_size) + ")");
}

} // namespace upix
