#include "jni_common.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <exception>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "utils/crypto_sodium.hpp"

using namespace upix;
using namespace upix::jni;

extern "C" {

JNIEXPORT jstring JNICALL
Java_io_upix_nativelib_NativeWorker_nativeRequestConnection(
    JNIEnv* env,
    jobject thiz,
    jstring host,
    jint port,
    jstring peer_pubkey_b64
) {
    (void)thiz;
    try {
        set_jni_last_error("");

        if (host == nullptr) {
            set_jni_last_error("requestConnection host is null");
            return nullptr;
        }
        if (port <= 0 || port > std::numeric_limits<uint16_t>::max()) {
            set_jni_last_error("requestConnection port is invalid");
            return nullptr;
        }

        std::string host_str;
        if (!read_jstring(env, host, host_str)) {
            set_jni_last_error("Failed to read requestConnection host from Java");
            return nullptr;
        }

        // peer_pubkey_b64 may be null/empty (manual connect by IP+port → TOFU mode,
        // server identity learned during handshake) or a 32-byte base64 (mDNS/QR →
        // strict MITM check).
        std::string peer_pubkey_b64_str;
        if (peer_pubkey_b64 != nullptr) {
            (void)read_jstring(env, peer_pubkey_b64, peer_pubkey_b64_str);
        }
        const bool tofu_mode = peer_pubkey_b64_str.empty();

        std::array<uint8_t, 32> peer_pk{};
        std::array<uint8_t, 32> learned_peer_pub{};
        if (!tofu_mode) {
            auto peer_pk_bytes = upix::base64_decode(peer_pubkey_b64_str);
            if (!peer_pk_bytes || peer_pk_bytes->size() != 32) {
                set_jni_last_error("invalid peer identity pubkey (expected 32-byte base64)");
                return nullptr;
            }
            std::memcpy(peer_pk.data(), peer_pk_bytes->data(), 32);
        }
        auto identity = identity_snapshot();
        if (!identity) {
            set_jni_last_error("identity not loaded; call loadIdentity first");
            return nullptr;
        }

        // Derive phone fingerprint from long-term identity pubkey for PC prompt.
        const std::string own_fingerprint = upix::fingerprint(identity->public_key());

        upix::TCPSocket socket;
        if (!socket.connect_with_timeout(host_str, static_cast<uint16_t>(port), CONNECT_TIMEOUT_MS)) {
            set_jni_last_error("requestConnection connect failed (timeout or unreachable): " +
                               host_str + ":" + std::to_string(port));
            return nullptr;
        }
        socket.set_timeout(IO_TIMEOUT_MS);

        std::string handshake_error;
        auto session = run_client_handshake(
            socket, peer_pk, *identity, handshake_error,
            tofu_mode, &learned_peer_pub
        );
        if (!session.has_value()) {
            set_jni_last_error("requestConnection handshake failed: " + handshake_error);
            return nullptr;
        }

        std::string pairing_error;
        const bool approved = perform_connect_request(
            socket,
            *session,
            "Upix-Android",
            own_fingerprint,
            pairing_error
        );
        if (!approved) {
            set_jni_last_error("requestConnection pairing failed: " + pairing_error);
            LOGW("Pairing rejected for %s:%d — %s",
                 host_str.c_str(), port, pairing_error.c_str());
            return nullptr;
        }

        // Resolve the server identity to return to Kotlin. In strict mode it's the
        // pre-known key; in TOFU mode it's the key learned during this handshake.
        const std::string result_pubkey_b64 = tofu_mode
            ? upix::base64_encode(learned_peer_pub.data(), learned_peer_pub.size())
            : peer_pubkey_b64_str;
        const auto& result_pubkey_arr = tofu_mode ? learned_peer_pub : peer_pk;

        LOGI("Pairing approved for %s:%d (tofu=%d, fp=%s)",
             host_str.c_str(), port, tofu_mode ? 1 : 0,
             upix::fingerprint(result_pubkey_arr).c_str());
        return env->NewStringUTF(result_pubkey_b64.c_str());
    } catch (const std::exception& exception) {
        set_jni_last_error(std::string("nativeRequestConnection failed: ") + exception.what());
        return nullptr;
    } catch (...) {
        set_jni_last_error("nativeRequestConnection failed: unknown native error");
        return nullptr;
    }
}

JNIEXPORT jstring JNICALL
Java_io_upix_nativelib_NativeWorker_nativeListPCModels(
    JNIEnv* env,
    jobject thiz,
    jstring host,
    jint port,
    jstring peer_pubkey_b64
) {
    (void)thiz;
    try {
        set_jni_last_error("");

        std::string host_str;
        uint16_t port_u16 = 0;
        std::array<uint8_t, 32> peer_pk{};
        if (!resolve_endpoint_params(env, host, port, peer_pubkey_b64,
                                     host_str, port_u16, peer_pk)) {
            return nullptr;
        }

        std::string link_error;
        auto link = open_paired_link(host_str, port_u16, peer_pk, link_error);
        if (!link.has_value()) {
            set_jni_last_error("Model list: " + link_error);
            return nullptr;
        }

        std::string send_error;
        static const uint8_t kEmptyPayload = 0;  // seal reads len=0 bytes from it
        if (!send_sealed(*link, upix::MessageType::MSG_MODEL_LIST_REQUEST,
                         &kEmptyPayload, 0, send_error)) {
            set_jni_last_error("Model list: " + send_error);
            return nullptr;
        }

        std::string frame_error;
        auto frame = recv_encrypted_frame(link->socket, link->session, frame_error);
        if (!frame) {
            set_jni_last_error("Model list: " + frame_error);
            return nullptr;
        }
        if (frame->first.type != upix::MessageType::MSG_MODEL_LIST_RESPONSE ||
            frame->second.size() < sizeof(upix::ModelListResponse)) {
            set_jni_last_error("Model list: unexpected response frame");
            return nullptr;
        }

        upix::ModelListResponse list_resp{};
        std::memcpy(&list_resp, frame->second.data(), sizeof(list_resp));
        const size_t expected = sizeof(list_resp) +
            static_cast<size_t>(list_resp.count) * sizeof(upix::ModelLibraryEntry);
        if (list_resp.count > 1024 || frame->second.size() < expected) {
            set_jni_last_error("Model list: payload truncated");
            return nullptr;
        }

        // One record per line: "name\tscale\tsize". Model names are sanitized
        // (alnum/_/-/space) on both ends, so tabs are safe separators.
        std::ostringstream out;
        for (uint32_t i = 0; i < list_resp.count; ++i) {
            upix::ModelLibraryEntry entry{};
            const size_t offset = sizeof(list_resp) +
                static_cast<size_t>(i) * sizeof(entry);
            std::memcpy(&entry, frame->second.data() + offset, sizeof(entry));
            out << entry.name << '\t' << entry.scale_factor << '\t' << entry.total_size << '\n';
        }
        set_jni_last_error("");
        return env->NewStringUTF(out.str().c_str());
    } catch (const std::exception& exception) {
        set_jni_last_error(std::string("nativeListPCModels failed: ") + exception.what());
        return nullptr;
    } catch (...) {
        set_jni_last_error("nativeListPCModels failed: unknown native error");
        return nullptr;
    }
}

JNIEXPORT jboolean JNICALL
Java_io_upix_nativelib_NativeWorker_nativeUploadModelToPC(
    JNIEnv* env,
    jobject thiz,
    jstring host,
    jint port,
    jstring peer_pubkey_b64,
    jstring model_name,
    jint scale_factor,
    jstring param_path,
    jstring bin_path
) {
    (void)thiz;
    try {
        set_jni_last_error("");

        std::string host_str;
        uint16_t port_u16 = 0;
        std::array<uint8_t, 32> peer_pk{};
        if (!resolve_endpoint_params(env, host, port, peer_pubkey_b64,
                                     host_str, port_u16, peer_pk)) {
            return JNI_FALSE;
        }
        if (model_name == nullptr || param_path == nullptr || bin_path == nullptr) {
            set_jni_last_error("Model upload: name/paths are null");
            return JNI_FALSE;
        }

        // Check sizes via the file system BEFORE reading: two near-limit files
        // would otherwise both be fully buffered in memory before the combined
        // cap below runs. Opening in ate mode seeks to the end without reading.
        auto stat_file_size = [&](jstring path_jstr, uint64_t& size_out) -> bool {
            std::string path;
            if (!read_jstring(env, path_jstr, path)) {
                set_jni_last_error("Model upload: failed to read path string");
                return false;
            }
            std::ifstream file(path, std::ios::binary | std::ios::ate);
            if (!file) {
                set_jni_last_error("Model upload: cannot open " + path);
                return false;
            }
            const std::streamoff size = file.tellg();
            if (size <= 0) {
                set_jni_last_error("Model upload: invalid file size for " + path);
                return false;
            }
            size_out = static_cast<uint64_t>(size);
            return true;
        };
        uint64_t param_file_size = 0;
        uint64_t bin_file_size = 0;
        if (!stat_file_size(param_path, param_file_size) ||
            !stat_file_size(bin_path, bin_file_size)) {
            return JNI_FALSE;
        }
        if (param_file_size > MAX_PAYLOAD_LENGTH || bin_file_size > MAX_PAYLOAD_LENGTH ||
            param_file_size + bin_file_size > MAX_PAYLOAD_LENGTH) {
            set_jni_last_error("Model upload: model exceeds transfer limit");
            return JNI_FALSE;
        }

        auto read_all = [&](jstring path_jstr, std::vector<uint8_t>& out) -> bool {
            std::string path;
            if (!read_jstring(env, path_jstr, path)) {
                set_jni_last_error("Model upload: failed to read path string");
                return false;
            }
            std::ifstream file(path, std::ios::binary);
            if (!file) {
                set_jni_last_error("Model upload: cannot open " + path);
                return false;
            }
            file.seekg(0, std::ios::end);
            const std::streamoff size = file.tellg();
            file.seekg(0, std::ios::beg);
            if (size <= 0 || static_cast<uint64_t>(size) > MAX_PAYLOAD_LENGTH) {
                set_jni_last_error("Model upload: invalid file size for " + path);
                return false;
            }
            out.resize(static_cast<size_t>(size));
            return static_cast<bool>(
                file.read(reinterpret_cast<char*>(out.data()), size));
        };

        std::vector<uint8_t> param_bytes;
        std::vector<uint8_t> bin_bytes;
        if (!read_all(param_path, param_bytes) || !read_all(bin_path, bin_bytes)) {
            return JNI_FALSE;
        }
        if (param_bytes.size() + bin_bytes.size() > MAX_PAYLOAD_LENGTH) {
            set_jni_last_error("Model upload: model exceeds transfer limit");
            return JNI_FALSE;
        }

        std::string name;
        if (!read_jstring(env, model_name, name)) {
            set_jni_last_error("Model upload: failed to read model name");
            return JNI_FALSE;
        }

        std::string link_error;
        auto link = open_paired_link(host_str, port_u16, peer_pk, link_error);
        if (!link.has_value()) {
            set_jni_last_error("Model upload: " + link_error);
            return JNI_FALSE;
        }

        upix::ModelUploadRequest req{};
        std::strncpy(req.name, name.c_str(), sizeof(req.name) - 1);
        req.scale_factor = static_cast<uint32_t>(std::max(scale_factor, 1));
        req.param_size = param_bytes.size();
        req.bin_size = bin_bytes.size();

        std::vector<uint8_t> plaintext(sizeof(req) + param_bytes.size() + bin_bytes.size());
        std::memcpy(plaintext.data(), &req, sizeof(req));
        std::memcpy(plaintext.data() + sizeof(req), param_bytes.data(), param_bytes.size());
        std::memcpy(plaintext.data() + sizeof(req) + param_bytes.size(),
                    bin_bytes.data(), bin_bytes.size());

        std::string send_error;
        if (!send_sealed(*link, upix::MessageType::MSG_MODEL_UPLOAD,
                         plaintext.data(), plaintext.size(), send_error)) {
            set_jni_last_error("Model upload: " + send_error);
            return JNI_FALSE;
        }

        std::string frame_error;
        auto frame = recv_encrypted_frame(link->socket, link->session, frame_error);
        if (!frame ||
            frame->first.type != upix::MessageType::MSG_MODEL_UPLOAD_RESPONSE ||
            frame->second.size() < sizeof(upix::ModelOpResponse)) {
            set_jni_last_error("Model upload: bad response (" + frame_error + ")");
            return JNI_FALSE;
        }
        upix::ModelOpResponse resp{};
        std::memcpy(&resp, frame->second.data(), sizeof(resp));
        if (resp.success == 0) {
            set_jni_last_error(std::string("Model upload rejected by PC: ") + resp.error);
            return JNI_FALSE;
        }
        set_jni_last_error("");
        LOGI("Model uploaded to PC: %s (%zu bytes)", name.c_str(),
             param_bytes.size() + bin_bytes.size());
        return JNI_TRUE;
    } catch (const std::exception& exception) {
        set_jni_last_error(std::string("nativeUploadModelToPC failed: ") + exception.what());
        return JNI_FALSE;
    } catch (...) {
        set_jni_last_error("nativeUploadModelToPC failed: unknown native error");
        return JNI_FALSE;
    }
}

JNIEXPORT jboolean JNICALL
Java_io_upix_nativelib_NativeWorker_nativeDownloadModelFromPC(
    JNIEnv* env,
    jobject thiz,
    jstring host,
    jint port,
    jstring peer_pubkey_b64,
    jstring model_name,
    jstring dest_param_path,
    jstring dest_bin_path
) {
    (void)thiz;
    try {
        set_jni_last_error("");

        std::string host_str;
        uint16_t port_u16 = 0;
        std::array<uint8_t, 32> peer_pk{};
        if (!resolve_endpoint_params(env, host, port, peer_pubkey_b64,
                                     host_str, port_u16, peer_pk)) {
            return JNI_FALSE;
        }
        if (model_name == nullptr || dest_param_path == nullptr || dest_bin_path == nullptr) {
            set_jni_last_error("Model download: name/paths are null");
            return JNI_FALSE;
        }

        std::string name;
        if (!read_jstring(env, model_name, name)) {
            set_jni_last_error("Model download: failed to read model name");
            return JNI_FALSE;
        }

        std::string link_error;
        auto link = open_paired_link(host_str, port_u16, peer_pk, link_error);
        if (!link.has_value()) {
            set_jni_last_error("Model download: " + link_error);
            return JNI_FALSE;
        }

        upix::ModelDownloadRequest req{};
        std::strncpy(req.name, name.c_str(), sizeof(req.name) - 1);

        std::string send_error;
        if (!send_sealed(*link, upix::MessageType::MSG_MODEL_DOWNLOAD_REQUEST,
                         &req, sizeof(req), send_error)) {
            set_jni_last_error("Model download: " + send_error);
            return JNI_FALSE;
        }

        std::string frame_error;
        auto frame = recv_encrypted_frame(link->socket, link->session, frame_error);
        if (!frame ||
            frame->first.type != upix::MessageType::MSG_MODEL_DOWNLOAD_RESPONSE ||
            frame->second.size() < sizeof(upix::ModelDownloadResponse)) {
            set_jni_last_error("Model download: bad response (" + frame_error + ")");
            return JNI_FALSE;
        }
        upix::ModelDownloadResponse resp{};
        std::memcpy(&resp, frame->second.data(), sizeof(resp));
        if (resp.success == 0) {
            set_jni_last_error(std::string("Model download failed on PC: ") + resp.error);
            return JNI_FALSE;
        }
        // Security: validate declared sizes against the actual frame before use.
        if (resp.param_size == 0 || resp.bin_size == 0 ||
            resp.param_size > MAX_PAYLOAD_LENGTH || resp.bin_size > MAX_PAYLOAD_LENGTH ||
            resp.param_size + resp.bin_size > MAX_PAYLOAD_LENGTH ||
            sizeof(resp) + resp.param_size + resp.bin_size != frame->second.size()) {
            set_jni_last_error("Model download: payload truncated or oversized");
            return JNI_FALSE;
        }

        auto write_file = [&](jstring path_jstr, const uint8_t* data, uint64_t size) -> bool {
            std::string path;
            if (!read_jstring(env, path_jstr, path)) {
                set_jni_last_error("Model download: failed to read destination path");
                return false;
            }
            std::ofstream file(path, std::ios::binary | std::ios::trunc);
            if (!file) {
                set_jni_last_error("Model download: cannot open " + path);
                return false;
            }
            file.write(reinterpret_cast<const char*>(data),
                       static_cast<std::streamsize>(size));
            file.close();
            if (!file) {
                set_jni_last_error("Model download: write failed for " + path);
                return false;
            }
            return true;
        };

        const uint8_t* param_begin = frame->second.data() + sizeof(resp);
        const uint8_t* bin_begin = param_begin + resp.param_size;
        if (!write_file(dest_param_path, param_begin, resp.param_size)) {
            return JNI_FALSE;
        }
        if (!write_file(dest_bin_path, bin_begin, resp.bin_size)) {
            return JNI_FALSE;
        }
        set_jni_last_error("");
        LOGI("Model downloaded from PC: %s (%llu bytes)",
             name.c_str(), static_cast<unsigned long long>(resp.total_size));
        return JNI_TRUE;
    } catch (const std::exception& exception) {
        set_jni_last_error(std::string("nativeDownloadModelFromPC failed: ") + exception.what());
        return JNI_FALSE;
    } catch (...) {
        set_jni_last_error("nativeDownloadModelFromPC failed: unknown native error");
        return JNI_FALSE;
    }
}

JNIEXPORT jboolean JNICALL
Java_io_upix_nativelib_NativeWorker_nativeLoadIdentity(
    JNIEnv* env,
    jobject thiz,
    jstring identity_path
) {
    (void)thiz;
    if (identity_path == nullptr) {
        set_jni_last_error("identity path is null");
        return JNI_FALSE;
    }
    std::string path_str;
    if (!read_jstring(env, identity_path, path_str)) {
        set_jni_last_error("failed to read identity path string");
        return JNI_FALSE;
    }

    try {
        auto identity = std::make_shared<const upix::IdentityKey>(
            upix::IdentityKey::load_or_create(path_str));
        set_identity(std::move(identity));
        LOGI("Identity loaded from %s, fingerprint will be derived on connect", path_str.c_str());
        set_jni_last_error("");
        return JNI_TRUE;
    } catch (const std::exception& e) {
        set_jni_last_error(std::string("failed to load/create identity: ") + e.what());
        LOGE("Identity load failed: %s", e.what());
        return JNI_FALSE;
    } catch (...) {
        set_jni_last_error("failed to load/create identity: unknown native error");
        LOGE("Identity load failed: unknown error");
        return JNI_FALSE;
    }
}

}  // extern "C"
