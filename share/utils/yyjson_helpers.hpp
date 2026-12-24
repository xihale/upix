#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <vector>

#include <yyjson.h>

namespace upix::detail {

struct YyjsonDocDeleter {
    void operator()(yyjson_doc* p) const noexcept { yyjson_doc_free(p); }
};
struct YyjsonMutDocDeleter {
    void operator()(yyjson_mut_doc* p) const noexcept { yyjson_mut_doc_free(p); }
};
struct YyjsonStrDeleter {
    void operator()(char* p) const noexcept { std::free(p); }
};

using YyjsonDocPtr = std::unique_ptr<yyjson_doc, YyjsonDocDeleter>;
using YyjsonMutDocPtr = std::unique_ptr<yyjson_mut_doc, YyjsonMutDocDeleter>;
using YyjsonStrPtr = std::unique_ptr<char, YyjsonStrDeleter>;

inline auto parse_json_object(std::string_view json, std::string& error_out)
    -> YyjsonDocPtr {
    yyjson_read_err err{};
    const char* data = json.empty() ? "" : json.data();
    YyjsonDocPtr doc{
        yyjson_read_opts(const_cast<char*>(data), json.size(),
                         YYJSON_READ_NOFLAG, nullptr, &err)};
    if (!doc) {
        error_out = std::format("{} (at byte {})",
                                err.msg ? err.msg : "invalid JSON", err.pos);
        return nullptr;
    }
    yyjson_val* root = yyjson_doc_get_root(doc.get());
    if (!yyjson_is_obj(root)) {
        error_out = "root must be a JSON object";
        return nullptr;
    }
    return doc;
}

template <typename T>
struct JsonMeta;

template <typename T, typename Member>
struct JsonField {
    const char* key;
    Member T::* member;
};

template <typename T, typename Member>
JsonField(const char*, Member T::*) -> JsonField<T, Member>;

template <typename T>
concept JsonDescribed = requires {
    JsonMeta<std::remove_cvref_t<T>>::fields;
};

template <typename T>
concept JsonSignedInt = std::signed_integral<T> && !std::same_as<T, bool>;

template <typename T>
concept JsonUnsignedInt = std::unsigned_integral<T> && !std::same_as<T, bool>;

template <typename T>
concept JsonScalar =
    std::same_as<T, bool> ||
    JsonSignedInt<T> ||
    JsonUnsignedInt<T> ||
    std::floating_point<T> ||
    std::same_as<T, std::string>;

template <typename T>
struct JsonEnumTraits;

template <typename T>
concept JsonEnum = std::is_enum_v<T> && requires(T v, std::string_view sv) {
    { JsonEnumTraits<std::remove_cvref_t<T>>::to_string(v) } -> std::convertible_to<std::string_view>;
    { JsonEnumTraits<std::remove_cvref_t<T>>::parse(sv) } -> std::same_as<std::optional<std::remove_cvref_t<T>>>;
};

template <typename T>
struct is_std_vector : std::false_type {};

template <typename Elem, typename Alloc>
struct is_std_vector<std::vector<Elem, Alloc>> : std::true_type {};

template <typename T>
concept JsonSignedIntVector =
    is_std_vector<std::remove_cvref_t<T>>::value &&
    JsonSignedInt<typename std::remove_cvref_t<T>::value_type>;

template <typename T>
concept JsonCodecType =
    JsonScalar<T> || JsonEnum<T> || JsonDescribed<T> || JsonSignedIntVector<T>;

template <JsonSignedInt T>
constexpr auto json_int_range_label() noexcept -> const char* {
    if constexpr (std::same_as<T, int>) {
        return "int";
    } else if constexpr (std::same_as<T, int64_t>) {
        return "int64";
    } else {
        return "integer";
    }
}

template <JsonCodecType T>
auto read_json_field(yyjson_val* obj, const char* key, T& out,
                     std::string& error_out) -> bool;

template <JsonDescribed T>
inline auto read_json_object(yyjson_val* obj, T& out, std::string& error_out)
    -> bool {
    if (!yyjson_is_obj(obj)) {
        error_out = "JSON value must be an object";
        return false;
    }
    return std::apply(
        [&](const auto&... field) {
            return (... && read_json_field(obj, field.key, out.*(field.member),
                                           error_out));
        },
        JsonMeta<std::remove_cvref_t<T>>::fields);
}

template <JsonDescribed T>
inline void read_json_object_lenient(yyjson_val* obj, T& out) {
    if (!yyjson_is_obj(obj)) {
        return;
    }
    std::string ignored_err;
    std::apply(
        [&](const auto&... field) {
            (..., static_cast<void>(read_json_field(
                      obj, field.key, out.*(field.member), ignored_err)));
        },
        JsonMeta<std::remove_cvref_t<T>>::fields);
}

template <JsonCodecType T>
inline auto read_json_field(yyjson_val* obj, const char* key, T& out,
                            std::string& error_out) -> bool {
    yyjson_val* val = yyjson_obj_get(obj, key);
    if (!val) {
        return true;
    }
    if constexpr (std::same_as<T, bool>) {
        if (!yyjson_is_bool(val)) {
            error_out = std::format("field '{}' must be a boolean", key);
            return false;
        }
        out = yyjson_get_bool(val);
        return true;
    } else if constexpr (JsonSignedInt<T>) {
        if (!yyjson_is_int(val)) {
            error_out = std::format("field '{}' must be an integer", key);
            return false;
        }
        if (yyjson_is_uint(val)) {
            const uint64_t u = yyjson_get_uint(val);
            if (u > static_cast<uint64_t>(std::numeric_limits<T>::max())) {
                error_out = std::format("field '{}' is out of {} range", key,
                                        json_int_range_label<T>());
                return false;
            }
            out = static_cast<T>(u);
            return true;
        }
        const int64_t s = yyjson_get_sint(val);
        if (s < static_cast<int64_t>(std::numeric_limits<T>::min()) ||
            s > static_cast<int64_t>(std::numeric_limits<T>::max())) {
            error_out = std::format("field '{}' is out of {} range", key,
                                    json_int_range_label<T>());
            return false;
        }
        out = static_cast<T>(s);
        return true;
    } else if constexpr (JsonUnsignedInt<T>) {
        if (!yyjson_is_uint(val)) {
            error_out =
                std::format("field '{}' must be a non-negative integer", key);
            return false;
        }
        const uint64_t u = yyjson_get_uint(val);
        if (u > static_cast<uint64_t>(std::numeric_limits<T>::max())) {
            error_out = std::format("field '{}' is out of range", key);
            return false;
        }
        out = static_cast<T>(u);
        return true;
    } else if constexpr (std::floating_point<T>) {
        if (!yyjson_is_num(val)) {
            error_out = std::format("field '{}' must be a number", key);
            return false;
        }
        out = static_cast<T>(yyjson_get_num(val));
        return true;
    } else if constexpr (std::same_as<T, std::string>) {
        if (!yyjson_is_str(val)) {
            error_out = std::format("field '{}' must be a string", key);
            return false;
        }
        if (const char* s = yyjson_get_str(val)) {
            out.assign(s, yyjson_get_len(val));
        } else {
            out.clear();
        }
        return true;
    } else if constexpr (JsonEnum<T>) {
        if (!yyjson_is_str(val)) {
            error_out = std::format("field '{}' must be a string", key);
            return false;
        }
        const char* s = yyjson_get_str(val);
        const std::string_view sv = s ? std::string_view(s, yyjson_get_len(val)) : std::string_view{};
        auto parsed = JsonEnumTraits<T>::parse(sv);
        if (!parsed.has_value()) {
            error_out = std::format("field '{}' has invalid value '{}'", key, sv);
            return false;
        }
        out = *parsed;
        return true;
    } else if constexpr (JsonSignedIntVector<T>) {
        using Elem = typename std::remove_cvref_t<T>::value_type;
        if (!yyjson_is_arr(val)) {
            error_out = std::format("field '{}' must be an array", key);
            return false;
        }
        out.clear();
        out.reserve(yyjson_arr_size(val));
        size_t idx = 0;
        size_t max = 0;
        yyjson_val* item = nullptr;
        yyjson_arr_foreach(val, idx, max, item) {
            if (!yyjson_is_int(item)) {
                error_out = std::format("{}[{}] must be an integer", key, idx);
                return false;
            }
            if (yyjson_is_uint(item)) {
                const uint64_t u = yyjson_get_uint(item);
                if (u > static_cast<uint64_t>(std::numeric_limits<Elem>::max())) {
                    error_out = std::format("{}[{}] is out of {} range", key, idx,
                                            json_int_range_label<Elem>());
                    return false;
                }
                out.push_back(static_cast<Elem>(u));
            } else {
                const int64_t s = yyjson_get_sint(item);
                if (s < static_cast<int64_t>(std::numeric_limits<Elem>::min()) ||
                    s > static_cast<int64_t>(std::numeric_limits<Elem>::max())) {
                    error_out = std::format("{}[{}] is out of {} range", key, idx,
                                            json_int_range_label<Elem>());
                    return false;
                }
                out.push_back(static_cast<Elem>(s));
            }
        }
        return true;
    } else if constexpr (JsonDescribed<T>) {
        if (!yyjson_is_obj(val)) {
            error_out = std::format("field '{}' must be an object", key);
            return false;
        }
        return read_json_object(val, out, error_out);
    }
}

template <JsonDescribed T, typename OutContainer>
inline auto read_json_array(yyjson_val* obj, const char* key, OutContainer& out,
                            std::string& error_out) -> bool {
    yyjson_val* arr = yyjson_obj_get(obj, key);
    if (!arr) {
        return true;
    }
    if (!yyjson_is_arr(arr)) {
        error_out = std::format("field '{}' must be an array", key);
        return false;
    }
    out.reserve(out.size() + yyjson_arr_size(arr));
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* item = nullptr;
    yyjson_arr_foreach(arr, idx, max, item) {
        if (!yyjson_is_obj(item)) {
            error_out = std::format("{}[{}] must be an object", key, idx);
            return false;
        }
        T entry{};
        if (!read_json_object(item, entry, error_out)) {
            return false;
        }
        out.push_back(std::move(entry));
    }
    return true;
}

template <JsonCodecType T>
auto write_json_field(yyjson_mut_doc* doc, yyjson_mut_val* obj, const char* key,
                      const T& val) -> bool;

template <JsonDescribed T>
inline auto write_json_object(yyjson_mut_doc* doc, yyjson_mut_val* obj,
                              const T& in) -> bool {
    if (!doc || !obj) {
        return false;
    }
    return std::apply(
        [&](const auto&... field) {
            return (... &&
                    write_json_field(doc, obj, field.key, in.*(field.member)));
        },
        JsonMeta<std::remove_cvref_t<T>>::fields);
}

template <JsonCodecType T>
inline auto write_json_field(yyjson_mut_doc* doc, yyjson_mut_val* obj,
                             const char* key, const T& val) -> bool {
    if constexpr (std::same_as<T, bool>) {
        return yyjson_mut_obj_add_bool(doc, obj, key, val);
    } else if constexpr (JsonSignedInt<T>) {
        return yyjson_mut_obj_add_sint(doc, obj, key, static_cast<int64_t>(val));
    } else if constexpr (JsonUnsignedInt<T>) {
        return yyjson_mut_obj_add_uint(doc, obj, key,
                                       static_cast<uint64_t>(val));
    } else if constexpr (std::floating_point<T>) {
        return yyjson_mut_obj_add_real(doc, obj, key, static_cast<double>(val));
    } else if constexpr (std::same_as<T, std::string>) {
        return yyjson_mut_obj_add_strncpy(doc, obj, key, val.data(),
                                          val.size());
    } else if constexpr (JsonEnum<T>) {
        const std::string_view sv = JsonEnumTraits<T>::to_string(val);
        return yyjson_mut_obj_add_strncpy(doc, obj, key, sv.data(), sv.size());
    } else if constexpr (JsonSignedIntVector<T>) {
        yyjson_mut_val* arr = yyjson_mut_arr(doc);
        if (!arr) {
            return false;
        }
        for (const auto& elem : val) {
            if (!yyjson_mut_arr_add_sint(doc, arr, static_cast<int64_t>(elem))) {
                return false;
            }
        }
        return yyjson_mut_obj_add_val(doc, obj, key, arr);
    } else if constexpr (JsonDescribed<T>) {
        yyjson_mut_val* child = yyjson_mut_obj(doc);
        if (!child || !write_json_object(doc, child, val)) {
            return false;
        }
        return yyjson_mut_obj_add_val(doc, obj, key, child);
    }
}

} // namespace upix::detail
