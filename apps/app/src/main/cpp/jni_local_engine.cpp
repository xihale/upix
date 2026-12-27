#include "jni_common.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <exception>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <vector>

#include "core/config.hpp"
#include "core/engine.hpp"
#include "core/gpu_deep_idle.hpp"
#include "core/tile_processor.hpp"
#include "utils/exif.hpp"
#include "utils/image.hpp"
#include "utils/sr_marker.hpp"

using namespace upix;
using namespace upix::jni;

namespace {

/// RAII pin guard for JNI jbyteArray read-only access (always releases with JNI_ABORT).
class ScopedByteArrayElements {
public:
    ScopedByteArrayElements(JNIEnv* env, jbyteArray array) noexcept
        : env_(env),
          array_(array),
          ptr_(env && array ? env->GetByteArrayElements(array, nullptr) : nullptr) {}

    ~ScopedByteArrayElements() {
        release();
    }

    ScopedByteArrayElements(const ScopedByteArrayElements&) = delete;
    ScopedByteArrayElements& operator=(const ScopedByteArrayElements&) = delete;

    const uint8_t* data() const noexcept {
        return reinterpret_cast<const uint8_t*>(ptr_);
    }

    void release() noexcept {
        if (ptr_ != nullptr) {
            env_->ReleaseByteArrayElements(array_, ptr_, JNI_ABORT);
            ptr_ = nullptr;
        }
    }

private:
    JNIEnv* env_;
    jbyteArray array_;
    jbyte* ptr_;
};

/// Per-session wrapper for local on-device inference, matching DistributedSession
/// in jni_remote_session.cpp. Owns the native Engine and a sticky lock-free
/// cancel flag polled by TileProcessor and LocalProgressBridge.
struct LocalEngineSession {
    std::unique_ptr<Engine> engine;
    std::atomic<bool> cancel_requested{false};
};

/// Thread-safe, throttled bridge from native tile callbacks to Kotlin
/// NCNNEngine.LocalProgressListener.onProgress(stage, percent, etaSeconds).
class LocalProgressBridge {
public:
    static constexpr auto kMinEmitInterval = std::chrono::milliseconds(250);

    LocalProgressBridge(
        JNIEnv* env,
        jobject listener,
        const std::atomic<bool>* cancel_requested = nullptr
    ) noexcept
        : owner_env_(env),
          cancel_requested_(cancel_requested),
          start_time_(std::chrono::steady_clock::now()) {
        if (env == nullptr || listener == nullptr) {
            return;
        }
        if (env->GetJavaVM(&jvm_) != JNI_OK || jvm_ == nullptr) {
            jvm_ = nullptr;
            return;
        }
        jclass local_cls = env->GetObjectClass(listener);
        if (local_cls == nullptr) {
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
            return;
        }
        jmethodID method = env->GetMethodID(local_cls, "onProgress", "(III)V");
        env->DeleteLocalRef(local_cls);
        if (method == nullptr) {
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
            return;
        }
        jobject global_ref = env->NewGlobalRef(listener);
        if (global_ref == nullptr) {
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
            return;
        }
        on_progress_ = method;
        global_listener_ = global_ref;
    }

    ~LocalProgressBridge() {
        if (global_listener_ != nullptr && owner_env_ != nullptr) {
            owner_env_->DeleteGlobalRef(global_listener_);
            global_listener_ = nullptr;
        }
    }

    LocalProgressBridge(const LocalProgressBridge&) = delete;
    LocalProgressBridge& operator=(const LocalProgressBridge&) = delete;

    bool valid() const noexcept {
        return jvm_ != nullptr && global_listener_ != nullptr && on_progress_ != nullptr;
    }

    bool is_canceled() const noexcept {
        return cancel_requested_ != nullptr &&
            cancel_requested_->load(std::memory_order_acquire);
    }

    void on_tile_progress(const ProcessingProgress& progress) noexcept {
        if (!valid() || is_canceled() || progress.total_tiles <= 0) {
            return;
        }
        const bool is_final = progress.completed_tiles >= progress.total_tiles;
        int percent = 0;
        if (is_final) {
            percent = 100;
        } else if (progress.completed_tiles > 0) {
            percent = std::clamp(
                static_cast<int>(std::lround(progress.percentage())),
                1,
                99
            );
        }

        int eta_seconds = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto now = std::chrono::steady_clock::now();
            if (percent == last_percent_) {
                return;
            }
            if (has_emitted_ && !is_final && (now - last_emit_time_) < kMinEmitInterval) {
                return;
            }
            if (progress.completed_tiles > 0 && progress.completed_tiles < progress.total_tiles) {
                const double elapsed_sec =
                    std::chrono::duration<double>(now - start_time_).count();
                const int remaining_tiles = progress.total_tiles - progress.completed_tiles;
                if (elapsed_sec > 0.0) {
                    const double raw_eta =
                        elapsed_sec * static_cast<double>(remaining_tiles) /
                        static_cast<double>(progress.completed_tiles);
                    if (std::isfinite(raw_eta) && raw_eta > 0.0) {
                        eta_seconds = static_cast<int>(std::min<double>(
                            std::ceil(raw_eta),
                            static_cast<double>(std::numeric_limits<int>::max())
                        ));
                    }
                }
            }
            last_percent_ = percent;
            last_emit_time_ = now;
            has_emitted_ = true;
        }

        if (is_canceled()) {
            return;
        }
        invoke_java(/*stage=*/0, percent, eta_seconds);
    }

    void on_encoding() noexcept {
        if (!valid() || is_canceled()) {
            return;
        }
        invoke_java(/*stage=*/1, /*percent=*/100, /*eta_seconds=*/0);
    }

private:
    void invoke_java(int stage, int percent, int eta_seconds) noexcept {
        JNIEnv* cb_env = nullptr;
        bool did_attach = false;
        const jint get_env_res =
            jvm_->GetEnv(reinterpret_cast<void**>(&cb_env), JNI_VERSION_1_6);
        if (get_env_res == JNI_EDETACHED) {
            if (jvm_->AttachCurrentThread(&cb_env, nullptr) != JNI_OK || cb_env == nullptr) {
                return;
            }
            did_attach = true;
        } else if (get_env_res != JNI_OK || cb_env == nullptr) {
            return;
        }

        if (cb_env->PushLocalFrame(4) == 0) {
            cb_env->CallVoidMethod(
                global_listener_,
                on_progress_,
                static_cast<jint>(stage),
                static_cast<jint>(percent),
                static_cast<jint>(eta_seconds)
            );
            if (cb_env->ExceptionCheck()) {
                cb_env->ExceptionClear();
            }
            cb_env->PopLocalFrame(nullptr);
        }

        if (did_attach) {
            jvm_->DetachCurrentThread();
        }
    }

    JNIEnv* owner_env_ = nullptr;
    JavaVM* jvm_ = nullptr;
    jobject global_listener_ = nullptr;
    jmethodID on_progress_ = nullptr;
    const std::atomic<bool>* cancel_requested_ = nullptr;
    std::chrono::steady_clock::time_point start_time_;
    std::mutex mutex_;
    std::chrono::steady_clock::time_point last_emit_time_{};
    int last_percent_ = -1;
    bool has_emitted_ = false;
};

}  // namespace

extern "C" {

JNIEXPORT jlong JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeInit(
    JNIEnv* env,
    jobject thiz,
    jint device_type
) {
    try {
        (void)env;
        (void)thiz;
        auto engine = create_ncnn_engine();
        if (!engine) {
            set_jni_last_error("Failed to create engine");
            LOGE("Failed to create engine");
            return 0;
        }

        DeviceType preferred = (device_type == 1) ? DeviceType::GPU_VULKAN : DeviceType::CPU;
        auto result = engine->initialize(preferred);

        if (!result.has_value()) {
            set_jni_last_error(std::format("Failed to initialize engine: {}", result.error().message));
            LOGE("Failed to initialize engine: %s", result.error().message.c_str());
            return 0;
        }

        if (preferred == DeviceType::GPU_VULKAN && engine->current_device() != DeviceType::GPU_VULKAN) {
            // GPU unavailable on this device — gracefully fall back to CPU instead of failing.
            LOGW("GPU unavailable, falling back to CPU for engine processing");
        }

        auto session = std::make_unique<LocalEngineSession>();
        session->engine = std::move(engine);

        set_jni_last_error("");
        LOGI("Engine initialized with device type: %d", device_type);
        return reinterpret_cast<jlong>(session.release());
    } catch (const std::exception& exception) {
        set_jni_last_error(std::format("nativeInit failed: {}", exception.what()));
        return 0;
    } catch (...) {
        set_jni_last_error("nativeInit failed: unknown native error");
        return 0;
    }
}

JNIEXPORT jboolean JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeLoadModel(
    JNIEnv* env,
    jobject thiz,
    jlong engine_ptr,
    jstring model_path
) {
    (void)thiz;
    try {
        if (engine_ptr == 0) {
            set_jni_last_error("nativeLoadModel called with null engine pointer");
            return JNI_FALSE;
        }

        auto* session = reinterpret_cast<LocalEngineSession*>(engine_ptr);
        if (session->engine == nullptr) {
            set_jni_last_error("nativeLoadModel called with uninitialized engine session");
            return JNI_FALSE;
        }
        Engine* engine = session->engine.get();
        auto base_path = read_jstring(env, model_path);
        if (!base_path) {
            set_jni_last_error("Failed to read model path string from Java");
            return JNI_FALSE;
        }

        std::string param_path = std::format("{}.param", *base_path);
        std::string bin_path = std::format("{}.bin", *base_path);

        LOGI("Loading model: %s", base_path->c_str());

        auto result = engine->load_model(param_path, bin_path);

        if (!result.has_value()) {
            const std::string error_message = std::format(
                "nativeLoadModel failed code={} message={}",
                result.error().code,
                result.error().message);
            set_jni_last_error(error_message);
            LOGE("%s", error_message.c_str());
            return JNI_FALSE;
        }

        set_jni_last_error("");
        return JNI_TRUE;
    } catch (const std::exception& exception) {
        set_jni_last_error(std::format("nativeLoadModel failed: {}", exception.what()));
        return JNI_FALSE;
    } catch (...) {
        set_jni_last_error("nativeLoadModel failed: unknown native error");
        return JNI_FALSE;
    }
}

JNIEXPORT jstring JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeGetLastError(
    JNIEnv* env,
    jobject thiz
) {
    (void)thiz;
    try {
        const std::string last_error = get_jni_last_error();
        return env->NewStringUTF(last_error.c_str());
    } catch (const std::exception& exception) {
        set_jni_last_error(std::format("nativeGetLastError failed: {}", exception.what()));
    } catch (...) {
        set_jni_last_error("nativeGetLastError failed: unknown native error");
    }
    return nullptr;
}

// SR-marker probe for the planner: scans the encoded input bytes for this
// tool's own XMP marker. Returns "model|scale|ts" when found, null when the
// input is not one of our outputs (or is unreadable — callers treat that as
// "process normally").
JNIEXPORT jstring JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeProbeSrMarker(
    JNIEnv* env,
    jobject thiz,
    jbyteArray encoded_image
) {
    (void)thiz;
    try {
        if (encoded_image == nullptr) return nullptr;
        const jsize size = env->GetArrayLength(encoded_image);
        if (size <= 0) return nullptr;
        jbyte* bytes = env->GetByteArrayElements(encoded_image, nullptr);
        if (bytes == nullptr) return nullptr;
        auto marker = sr_marker::probe(reinterpret_cast<const uint8_t*>(bytes),
                                       static_cast<size_t>(size));
        env->ReleaseByteArrayElements(encoded_image, bytes, JNI_ABORT);
        if (!marker.has_value()) return nullptr;
        const std::string formatted = std::format(
            "{}|{}|{}", marker->model, marker->scale, marker->ts);
        return env->NewStringUTF(formatted.c_str());
    } catch (const std::exception& exception) {
        set_jni_last_error(std::format("nativeProbeSrMarker failed: {}", exception.what()));
        return nullptr;
    } catch (...) {
        set_jni_last_error("nativeProbeSrMarker failed: unknown native error");
        return nullptr;
    }
}

JNIEXPORT jstring JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeCapabilities(JNIEnv* env, jobject thiz) {
    (void)thiz;
    // Comma-separated build capabilities; the Kotlin layer uses these to gate
    // AVIF output/input availability (compile-time optional codecs, root
    // xmake.lua). Empty = baseline build (no AVIF encode, platform-only decode).
    // Baseline: libjpeg/libpng/libwebp are always linked, so the native input
    // decode path (jpeg/png/webp, no Bitmap) is always available. Kotlin gates
    // the route on this token, which also covers an older .so without it.
    std::string caps = "native-decode";
#if defined(UPIX_WITH_AVIF_ENCODER)
    caps += ",avif-encode";
#endif
#if defined(UPIX_WITH_AVIF_DECODER)
    caps += ",avif-decode";
#endif
    return env->NewStringUTF(caps.c_str());
}

// AVIF capabilities of the paired PC, learned from the latest successful
// pairing handshake (CONNECT_RESPONSE). Same comma-token format as
// nativeCapabilities(); empty = unknown / nothing learned yet.
JNIEXPORT jstring JNICALL
Java_io_upix_nativelib_NCNNEngine_nativePeerCapabilities(JNIEnv* env, jobject thiz) {
    (void)thiz;
    std::string caps;
    if (g_peer_avif_decode.load()) {
        caps += "avif-decode";
    }
    if (g_peer_avif_encode.load()) {
        if (!caps.empty()) {
            caps += ",";
        }
        caps += "avif-encode";
    }
    if (g_peer_pipeline_depth.load() >= 1) {
        if (!caps.empty()) {
            caps += ",";
        }
        // Depth 2 = one task computing + one more fully staged on the wire.
        caps += "pipeline-ahead";
    }
    if (g_peer_pipeline_depth.load() >= 2) {
        // The PC keeps TWO workers alive (task N computes while N+1 is fully
        // staged and its worker queued), so the engine may ALSO upload N+2
        // during N's result wait — that keeps the phone's post-receive
        // persist/commit work overlapped with PC inference of the next image.
        caps += ",pipeline-deep";
    }
    if (g_peer_custom_sizing.load()) {
        if (!caps.empty()) {
            caps += ",";
        }
        caps += "custom-sizing";
    }
    return env->NewStringUTF(caps.c_str());
}

// Decode an encoded image buffer into packed RGB888 via the native Image
// pipeline. out_meta[0..2] = width, height, channels; returns the pixel bytes.
//
// `format` picks the decoder ("jpg"/"png"/"webp"/"avif"). The Kotlin input path
// uses this as the PRIMARY decoder for jpeg/png/webp — no Bitmap, no ARGB->RGB
// strip extraction, so a 12MP input costs one RGB frame instead of Bitmap +
// rotated copy + strip buffer. The AVIF case keeps its old role: a fallback for
// when the platform decoder is unavailable (compile-time decoder option).
//
// JPEG EXIF orientation is baked into the pixels (same helper as the CLI/remote
// path) so portrait shots stay upright, and non-3-channel decodes (grayscale
// PNG, RGBA) are normalized to packed RGB to keep this one contract.
JNIEXPORT jbyteArray JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeDecodeImage(
    JNIEnv* env,
    jobject thiz,
    jbyteArray encoded,
    jstring format,
    jint exif_orientation,
    jlongArray out_meta,
    jobjectArray out_image_metadata
) {
    (void)thiz;
    try {
        if (encoded == nullptr || format == nullptr || out_meta == nullptr ||
            env->GetArrayLength(out_meta) < 3) {
            set_jni_last_error("nativeDecodeImage: invalid arguments");
            return nullptr;
        }
        auto format_name = read_jstring(env, format);
        if (!format_name || format_name->empty()) {
            set_jni_last_error("nativeDecodeImage: missing input format");
            return nullptr;
        }
        const jsize size = env->GetArrayLength(encoded);
        if (size <= 0) {
            set_jni_last_error("nativeDecodeImage: empty input");
            return nullptr;
        }
        ScopedByteArrayElements encoded_bytes(env, encoded);
        if (!encoded_bytes.data()) {
            set_jni_last_error("nativeDecodeImage: failed to access input array");
            return nullptr;
        }
        const std::span<const uint8_t> encoded_span(
            encoded_bytes.data(), static_cast<size_t>(size));

        auto image_result = Image::load_from_memory(*format_name, encoded_span);
        if (!image_result) {
            set_jni_last_error(std::format("nativeDecodeImage: {}", image_result.error().message));
            return nullptr;
        }
        Image& image = image_result.value();

        // Portrait inputs: bake the EXIF transform into the decoded grid so the
        // upscale runs on the upright frame (same helper as the CLI/remote
        // path). JPEG orientation is parsed here from the encoded bytes; PNG and
        // WebP EXIF are only readable by the Kotlin ExifInterface, so their code
        // arrives as a parameter. AVIF keeps its libavif irot/imir semantics.
        int orientation = 1;
        if (*format_name == "jpg" || *format_name == "jpeg") {
            orientation =
                exif::parse_jpeg_exif_orientation(encoded_span.data(), encoded_span.size());
        } else if (exif_orientation >= 2 && exif_orientation <= 8) {
            orientation = static_cast<int>(exif_orientation);
        }
        encoded_bytes.release();
        if (orientation != 1 &&
            !exif::autorotate_image(image, orientation)) {
            LOGE("nativeDecodeImage: failed to apply EXIF orientation %d", orientation);
        }

        if (image.channels() != 3) {
            auto converted = convert_image_channels(image, 3);
            if (!converted) {
                set_jni_last_error(
                    std::format("nativeDecodeImage: {}", converted.error().message));
                return nullptr;
            }
            image = std::move(converted.value());
        }

        const size_t pixel_bytes_size = image.size();
        if (pixel_bytes_size == 0 ||
            pixel_bytes_size >
                static_cast<size_t>(std::numeric_limits<jsize>::max())) {
            set_jni_last_error("nativeDecodeImage: decoded image too large");
            return nullptr;
        }
        const jlong meta[3] = {
            image.width(), image.height(), static_cast<jlong>(image.channels())};
        env->SetLongArrayRegion(out_meta, 0, 3, meta);
        const jsize pixel_bytes = static_cast<jsize>(pixel_bytes_size);
        jbyteArray pixels = env->NewByteArray(pixel_bytes);
        if (pixels == nullptr) {
            set_jni_last_error(
                "nativeDecodeImage: failed to allocate output array");
            return nullptr;
        }
        env->SetByteArrayRegion(
            pixels, 0, pixel_bytes,
            reinterpret_cast<const jbyte*>(image.data()));

        if (out_image_metadata != nullptr && env->GetArrayLength(out_image_metadata) >= 1) {
            jbyteArray meta_arr = nullptr;
            const auto serialized = serialize_image_metadata(image.metadata());
            if (!serialized.empty() &&
                serialized.size() <= static_cast<size_t>(std::numeric_limits<jsize>::max())) {
                meta_arr = env->NewByteArray(static_cast<jsize>(serialized.size()));
                if (meta_arr != nullptr) {
                    env->SetByteArrayRegion(
                        meta_arr, 0, static_cast<jsize>(serialized.size()),
                        reinterpret_cast<const jbyte*>(serialized.data()));
                } else {
                    LOGW("nativeDecodeImage: failed to allocate metadata array (%zu bytes); continuing without metadata",
                         serialized.size());
                    if (env->ExceptionCheck()) {
                        env->ExceptionClear();
                    }
                }
            }
            env->SetObjectArrayElement(out_image_metadata, 0, meta_arr);
            if (meta_arr != nullptr) {
                env->DeleteLocalRef(meta_arr);
            }
        }
        return pixels;
    } catch (const std::exception& e) {
        set_jni_last_error(std::format("nativeDecodeImage failed: {}", e.what()));
        return nullptr;
    } catch (...) {
        set_jni_last_error("nativeDecodeImage failed: unknown native error");
        return nullptr;
    }
}

// Lightweight container metadata extraction (EXIF/ICC/PNG chunks) for the
// Android BitmapFactory fallback path. Resets EXIF IFD0 Orientation to 1
// because the fallback decoder bakes orientation into the RGB pixels. Returns
// null when the container has no supported metadata or on any parse error.
JNIEXPORT jbyteArray JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeExtractMetadata(
    JNIEnv* env,
    jobject thiz,
    jbyteArray encoded
) {
    (void)thiz;
    try {
        if (encoded == nullptr) {
            return nullptr;
        }
        const jsize size = env->GetArrayLength(encoded);
        if (size <= 0) {
            return nullptr;
        }
        ScopedByteArrayElements encoded_bytes(env, encoded);
        if (!encoded_bytes.data()) {
            return nullptr;
        }
        const auto metadata = extract_image_metadata(
            std::span<const uint8_t>(encoded_bytes.data(), static_cast<size_t>(size)),
            /*normalize_orientation=*/true);
        encoded_bytes.release();

        const auto serialized = serialize_image_metadata(metadata);
        if (serialized.empty() ||
            serialized.size() > static_cast<size_t>(std::numeric_limits<jsize>::max())) {
            return nullptr;
        }
        jbyteArray out = env->NewByteArray(static_cast<jsize>(serialized.size()));
        if (out == nullptr) {
            LOGW("nativeExtractMetadata: failed to allocate metadata array (%zu bytes)",
                 serialized.size());
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
            return nullptr;
        }
        env->SetByteArrayRegion(
            out, 0, static_cast<jsize>(serialized.size()),
            reinterpret_cast<const jbyte*>(serialized.data()));
        return out;
    } catch (const std::exception& e) {
        LOGW("nativeExtractMetadata failed (degrading gracefully): %s", e.what());
        return nullptr;
    } catch (...) {
        LOGW("nativeExtractMetadata failed (degrading gracefully): unknown native error");
        return nullptr;
    }
}

JNIEXPORT jbyteArray JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeProcessImage(
    JNIEnv* env,
    jobject thiz,
    jlong engine_ptr,
    jbyteArray input_image,
    jint width,
    jint height,
    jint channels,
    jstring output_format,
    jint output_quality,
    jint png_level,
    jint jpeg_subsampling,
    jint webp_method,
    jboolean webp_lossless,
    jint avif_speed,
    jint avif_subsampling,
    jint avif_threads,
    jdouble output_scale,
    jint output_width_req,
    jint output_height_req,
    jstring resize_filter,
    jbyteArray metadata_bytes,
    jobject progress_listener,
    jboolean tta_mode,
    jboolean double_upscale
) {
    (void)thiz;
    if (engine_ptr == 0 || input_image == nullptr) return nullptr;
    if (width <= 0 || height <= 0 || channels <= 0) {
        LOGE("Invalid input shape: width=%d, height=%d, channels=%d", width, height, channels);
        return nullptr;
    }

    auto* session = reinterpret_cast<LocalEngineSession*>(engine_ptr);
    if (session->engine == nullptr) {
        set_jni_last_error("nativeProcessImage called with uninitialized engine session");
        return nullptr;
    }
    if (session->cancel_requested.load(std::memory_order_acquire)) {
        const std::string message = "Local processing canceled";
        LOGI("%s", message.c_str());
        set_jni_last_error(message);
        return nullptr;
    }
    Engine* engine = session->engine.get();

    ProcessingConfig output_config;
    output_config.output_quality = std::clamp(static_cast<int>(output_quality), 1, 100);
    output_config.output_format = "png";
    if (auto fmt = read_jstring(env, output_format)) {
        output_config.output_format = normalize_output_format(*fmt);
    }
    if (output_config.output_format.empty()) {
        output_config.output_format = "png";
    }
    if (!is_supported_output_format(output_config.output_format)) {
        const std::string message = std::format(
            "Unsupported output format: {}", output_config.output_format);
        LOGE("%s", message.c_str());
        set_jni_last_error(message);
        return nullptr;
    }
    output_config.output_scale = static_cast<double>(output_scale);
    output_config.output_width = static_cast<int>(output_width_req);
    output_config.output_height = static_cast<int>(output_height_req);
    if (resize_filter != nullptr) {
        if (auto filter = read_jstring(env, resize_filter); filter && !filter->empty()) {
            output_config.resize_filter = *filter;
        }
    }
    output_config.tta_mode = (tta_mode != JNI_FALSE);
    output_config.double_upscale = (double_upscale != JNI_FALSE);

    const int scale_factor = std::max(engine->get_scale_factor(), 1);
    auto resolved_result = resolve_output_dimensions(
        static_cast<int>(width), static_cast<int>(height), scale_factor, output_config);
    if (!resolved_result.has_value()) {
        const std::string message = std::format(
            "Invalid output sizing configuration: {}", resolved_result.error());
        LOGE("%s", message.c_str());
        set_jni_last_error(message);
        return nullptr;
    }
    const ResolvedOutputSize resolved_size = resolved_result.value();

    const jsize input_size = env->GetArrayLength(input_image);
    const int64_t expected_input_size =
        static_cast<int64_t>(width) * static_cast<int64_t>(height) * static_cast<int64_t>(channels);
    if (expected_input_size <= 0 || expected_input_size > std::numeric_limits<jsize>::max()) {
        LOGE("Input dimensions overflow: width=%d, height=%d, channels=%d", width, height, channels);
        return nullptr;
    }
    if (input_size != static_cast<jsize>(expected_input_size)) {
        LOGE(
            "Input byte array size mismatch: actual=%d expected=%lld",
            input_size,
            static_cast<long long>(expected_input_size)
        );
        return nullptr;
    }

    // Validate intermediate and final two-pass dimensions before pinning input
    // or allocating the output buffer so oversized mobile jobs fail cleanly.
    const int64_t neural_scale = output_config.double_upscale
        ? static_cast<int64_t>(scale_factor) * static_cast<int64_t>(scale_factor)
        : static_cast<int64_t>(scale_factor);
    const int64_t output_width64 = static_cast<int64_t>(width) * neural_scale;
    const int64_t output_height64 = static_cast<int64_t>(height) * neural_scale;
    const uint64_t bpp = static_cast<uint64_t>(channels);
    const bool size_overflow =
        output_width64 > 0 && output_height64 > 0 &&
        (static_cast<uint64_t>(output_height64) > std::numeric_limits<size_t>::max() / bpp ||
         static_cast<uint64_t>(output_width64) >
             std::numeric_limits<size_t>::max() / (static_cast<uint64_t>(output_height64) * bpp));
    const int64_t output_size64 = size_overflow
        ? 0
        : output_width64 * output_height64 * static_cast<int64_t>(channels);
    if (output_width64 <= 0 || output_height64 <= 0 || size_overflow || output_size64 <= 0 ||
        output_width64 > std::numeric_limits<int>::max() ||
        output_height64 > std::numeric_limits<int>::max() ||
        output_size64 > std::numeric_limits<jsize>::max()) {
        const std::string message = std::format(
            "Output dimensions overflow: output_width={} output_height={} channels={}",
            output_width64,
            output_height64,
            channels
        );
        LOGE("%s", message.c_str());
        set_jni_last_error(message);
        return nullptr;
    }

    // Pinned, not copied. ART hands back the array's own data pointer for
    // GetByteArrayElements (byte arrays of this size live in the non-moving
    // large-object space), so holding it across TileProcessor execution costs
    // no extra bytes and only keeps the array from being moved. The pin is
    // dropped with JNI_ABORT as soon as inference returns, before encoding.
    jbyte* input_data = env->GetByteArrayElements(input_image, nullptr);
    if (input_data == nullptr) {
        LOGE("Failed to access input byte array elements");
        return nullptr;
    }

    const int output_width = static_cast<int>(output_width64);
    const int output_height = static_cast<int>(output_height64);

    // Clear stale errors so a successful call leaves nativeGetLastError()
    // empty; every nullptr return below sets a specific message instead.
    set_jni_last_error("");

    try {
        // Single output buffer: the upscaled frame is written straight into the
        // Image's own pixel storage (which carries the +16 byte tail the Vulkan
        // upload path reads past), and the encoder then reads that same block.
        Image output_image(output_width, output_height, channels);

        LocalProgressBridge progress_bridge(env, progress_listener, &session->cancel_requested);
        std::function<void(const ProcessingProgress&)> progress_cb;
        if (progress_bridge.valid()) {
            progress_cb = [&progress_bridge](const ProcessingProgress& progress) {
                progress_bridge.on_tile_progress(progress);
            };
        }

        TileConfig tile_config;
        tile_config.tile_size = output_config.tile_size;
        tile_config.overlap = output_config.tile_overlap;
        tile_config.batch_size = output_config.batch_size;
        tile_config.tta_mode = output_config.tta_mode;

        TileProcessor processor;
        auto result = processor.process_image_u8_multipass(
            reinterpret_cast<const uint8_t*>(input_data),
            output_image.data(),
            width,
            height,
            channels,
            *engine,
            tile_config,
            output_config.double_upscale,
            progress_cb,
            session->cancel_requested
        );

        env->ReleaseByteArrayElements(input_image, input_data, JNI_ABORT);
        input_data = nullptr;

        if (!result.has_value()) {
            if (result.error().code == 2 ||
                session->cancel_requested.load(std::memory_order_acquire)) {
                const std::string message = "Local processing canceled";
                LOGI("%s", message.c_str());
                set_jni_last_error(message);
                return nullptr;
            }
            const std::string message = std::format(
                "Engine processing failed: {}", result.error().message);
            LOGE("%s", message.c_str());
            set_jni_last_error(message);
            return nullptr;
        }

        if (session->cancel_requested.load(std::memory_order_acquire)) {
            const std::string message = "Local processing canceled";
            LOGI("%s", message.c_str());
            set_jni_last_error(message);
            return nullptr;
        }

        progress_bridge.on_encoding();

        if (resolved_size.needs_resize) {
            LOGI("Resizing output from %dx%d to %dx%d (%s)",
                 output_width, output_height,
                 resolved_size.width, resolved_size.height,
                 output_config.resize_filter.c_str());
            auto resized = resize_image(
                output_image,
                resolved_size.width,
                resolved_size.height,
                parse_resize_filter(output_config.resize_filter)
            );
            if (!resized.has_value()) {
                const std::string message = std::format(
                    "Post-upscale resize failed: {}", resized.error().message);
                LOGE("%s", message.c_str());
                set_jni_last_error(message);
                return nullptr;
            }
            output_image = std::move(resized.value());
        }

        if (session->cancel_requested.load(std::memory_order_acquire)) {
            const std::string message = "Local processing canceled";
            LOGI("%s", message.c_str());
            set_jni_last_error(message);
            return nullptr;
        }

        // Same SR marker the CLI writes, so phone-side outputs are
        // recognized on re-input (planner skips them by default).
        const int effective_marker_scale = std::max(
            1, static_cast<int>(std::lround(resolved_size.effective_scale)));
        const auto sr_xmp = sr_marker::build_xmp(
            engine->model_name(), effective_marker_scale,
            static_cast<int64_t>(time(nullptr)));
        const EncoderOptions encoder_opts = build_encoder_options(
            png_level,
            jpeg_subsampling,
            webp_method,
            webp_lossless,
            avif_speed,
            avif_subsampling,
            avif_threads
        );
        ImageMetadata output_metadata;
        if (metadata_bytes != nullptr) {
            const jsize meta_len = env->GetArrayLength(metadata_bytes);
            if (meta_len > 0) {
                ScopedByteArrayElements meta_view(env, metadata_bytes);
                if (meta_view.data() != nullptr) {
                    auto parsed = deserialize_image_metadata(
                        std::span<const uint8_t>(meta_view.data(), static_cast<size_t>(meta_len)));
                    if (parsed.has_value()) {
                        output_metadata = std::move(*parsed);
                    } else {
                        LOGW("nativeProcessImage: ignoring malformed serialized metadata (%d bytes)",
                             meta_len);
                    }
                }
            }
        }
        auto encoded_result = output_image.save_to_memory(
            output_config.output_format,
            output_config.output_quality,
            sr_xmp,
            encoder_opts,
            output_metadata
        );
        if (!encoded_result.has_value()) {
            const std::string message = std::format(
                "Failed to encode output image: {}", encoded_result.error().message);
            LOGE("%s", message.c_str());
            set_jni_last_error(message);
            return nullptr;
        }

        const auto& encoded = encoded_result.value();
        jbyteArray output = env->NewByteArray(static_cast<jsize>(encoded.size()));
        if (output == nullptr) {
            LOGE("Failed to allocate output byte array");
            set_jni_last_error("Failed to allocate output byte array");
            return nullptr;
        }
        env->SetByteArrayRegion(
            output,
            0,
            static_cast<jsize>(encoded.size()),
            reinterpret_cast<const jbyte*>(encoded.data())
        );
        return output;
    } catch (const std::bad_alloc&) {
        if (input_data != nullptr) {
            env->ReleaseByteArrayElements(input_image, input_data, JNI_ABORT);
        }
        LOGE(
            "Out of memory during native processing buffers: input=%dx%dx%d output=%dx%dx%d",
            width,
            height,
            channels,
            output_width,
            output_height,
            channels
        );
        set_jni_last_error(std::format(
            "Out of memory during native processing buffers: input={}x{}x{} output={}x{}x{}",
            width, height, channels, output_width, output_height, channels));
        return nullptr;
    } catch (const std::exception& exception) {
        if (input_data != nullptr) {
            env->ReleaseByteArrayElements(input_image, input_data, JNI_ABORT);
        }
        LOGE("Unexpected native processing exception: %s", exception.what());
        set_jni_last_error(std::format("Unexpected native processing exception: {}", exception.what()));
        return nullptr;
    } catch (...) {
        if (input_data != nullptr) {
            env->ReleaseByteArrayElements(input_image, input_data, JNI_ABORT);
        }
        LOGE("Unexpected native processing exception: unknown error");
        set_jni_last_error("Unexpected native processing exception: unknown native error");
        return nullptr;
    }
}

// Request cancellation of any in-flight local inference on this session.
// Lock-free, thread-safe, and non-blocking: sets the per-session sticky cancel
// flag with release ordering so TileProcessor exits at the next tile/TTA/pass
// boundary and LocalProgressBridge stops emitting callbacks immediately.
JNIEXPORT void JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeCancelLocalTask(
    JNIEnv* env,
    jobject thiz,
    jlong engine_ptr
) {
    (void)env;
    (void)thiz;
    if (engine_ptr == 0) return;
    auto* session = reinterpret_cast<LocalEngineSession*>(engine_ptr);
    session->cancel_requested.store(true, std::memory_order_release);
}

JNIEXPORT jint JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeGetScaleFactor(
    JNIEnv* env,
    jobject thiz,
    jlong engine_ptr
) {
    (void)env;
    (void)thiz;
    try {
        if (engine_ptr == 0) return 2;

        auto* session = reinterpret_cast<LocalEngineSession*>(engine_ptr);
        if (session->engine == nullptr) return 2;
        return session->engine->get_scale_factor();
    } catch (const std::exception& exception) {
        set_jni_last_error(std::format("nativeGetScaleFactor failed: {}", exception.what()));
        return 0;
    } catch (...) {
        set_jni_last_error("nativeGetScaleFactor failed: unknown native error");
        return 0;
    }
}

JNIEXPORT jint JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeGetCurrentDevice(
    JNIEnv* env,
    jobject thiz,
    jlong engine_ptr
) {
    (void)env;
    (void)thiz;
    try {
        if (engine_ptr == 0) return 0;

        auto* session = reinterpret_cast<LocalEngineSession*>(engine_ptr);
        if (session->engine == nullptr) return 0;
        return session->engine->current_device() == DeviceType::GPU_VULKAN ? 1 : 0;
    } catch (const std::exception& exception) {
        set_jni_last_error(std::format("nativeGetCurrentDevice failed: {}", exception.what()));
        return 0;
    } catch (...) {
        set_jni_last_error("nativeGetCurrentDevice failed: unknown native error");
        return 0;
    }
}

JNIEXPORT jstring JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeGetHardwareId(
    JNIEnv* env,
    jobject thiz,
    jlong engine_ptr
) {
    (void)thiz;
    try {
        if (engine_ptr == 0) return env->NewStringUTF("");

        auto* session = reinterpret_cast<LocalEngineSession*>(engine_ptr);
        if (session->engine == nullptr) return env->NewStringUTF("");
        const std::string hw_id = session->engine->hardware_id();
        return env->NewStringUTF(hw_id.c_str());
    } catch (const std::exception& exception) {
        set_jni_last_error(std::format("nativeGetHardwareId failed: {}", exception.what()));
        return nullptr;
    } catch (...) {
        set_jni_last_error("nativeGetHardwareId failed: unknown native error");
        return nullptr;
    }
}

JNIEXPORT jstring JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeDebugBlobScan(
    JNIEnv* env,
    jobject thiz,
    jlong engine_ptr,
    jbyteArray input_image,
    jint width,
    jint height,
    jint channels
) {
    (void)thiz;
    if (engine_ptr == 0 || input_image == nullptr) return nullptr;
    if (width <= 0 || height <= 0 || channels <= 0) {
        set_jni_last_error("nativeDebugBlobScan: invalid dimensions");
        return nullptr;
    }
    const jsize input_size = env->GetArrayLength(input_image);
    const int64_t expected =
        static_cast<int64_t>(width) * static_cast<int64_t>(height) * static_cast<int64_t>(channels);
    if (expected <= 0 || input_size != static_cast<jsize>(expected)) {
        set_jni_last_error("nativeDebugBlobScan: input byte array size mismatch");
        return nullptr;
    }
    jbyte* input_data = env->GetByteArrayElements(input_image, nullptr);
    if (input_data == nullptr) {
        set_jni_last_error("nativeDebugBlobScan: failed to access input bytes");
        return nullptr;
    }
    std::string report;
    try {
        auto* session = reinterpret_cast<LocalEngineSession*>(engine_ptr);
        if (session->engine == nullptr) {
            report = "nativeDebugBlobScan failed: uninitialized engine session";
        } else {
            report = session->engine->debug_blob_scan(
                reinterpret_cast<const uint8_t*>(input_data),
                width,
                height,
                channels
            );
        }
    } catch (const std::exception& exception) {
        report = std::format("nativeDebugBlobScan failed: {}", exception.what());
    } catch (...) {
        report = "nativeDebugBlobScan failed: unknown native error";
    }
    env->ReleaseByteArrayElements(input_image, input_data, JNI_ABORT);
    return env->NewStringUTF(report.c_str());
}

// Diagnostic: ncnn logs failures to stderr and the engine logger writes
// stdout — Android discards both. Point fd 1 and fd 2 at one file so all of
// it becomes retrievable on-device.
JNIEXPORT jboolean JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeRedirectStderr(
    JNIEnv* env,
    jobject thiz,
    jstring path
) {
    (void)thiz;
    auto path_str = read_jstring(env, path);
    if (!path_str) {
        return JNI_FALSE;
    }
    fflush(stderr);
    fflush(stdout);
    const int fd = open(path_str->c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        if (fd > STDERR_FILENO) close(fd);
    }
    return fd >= 0 ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeRelease(
    JNIEnv* env,
    jobject thiz,
    jlong engine_ptr
) {
    (void)env;
    (void)thiz;
    try {
        if (engine_ptr == 0) return;

        auto* session = reinterpret_cast<LocalEngineSession*>(engine_ptr);
        delete session;
        trim_process_memory();
        LOGI("Engine released");
    } catch (const std::exception& exception) {
        set_jni_last_error(std::format("nativeRelease failed: {}", exception.what()));
    } catch (...) {
        set_jni_last_error("nativeRelease failed: unknown native error");
    }
}

JNIEXPORT jboolean JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeReleaseGpuMemory(
    JNIEnv* env,
    jobject thiz
) {
    (void)env;
    (void)thiz;
    try {
        const bool released = deep_idle_force_release_gpu();
        trim_process_memory();
        LOGI("nativeReleaseGpuMemory: released=%d, liveEngines=%d",
             released ? 1 : 0, live_engine_count());
        return released ? JNI_TRUE : JNI_FALSE;
    } catch (const std::exception& exception) {
        set_jni_last_error(std::format("nativeReleaseGpuMemory failed: {}", exception.what()));
        return JNI_FALSE;
    } catch (...) {
        set_jni_last_error("nativeReleaseGpuMemory failed: unknown native error");
        return JNI_FALSE;
    }
}

}  // extern "C"
