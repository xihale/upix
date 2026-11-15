#pragma once

#include <cstdint>
#include <cstdlib>
#include <format>
#include <limits>
#include <memory>
#include <string>
#include <string_view>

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

inline auto read_json_int(yyjson_val* obj, const char* key, int& out,
                          std::string& error_out) -> bool {
    yyjson_val* val = yyjson_obj_get(obj, key);
    if (!val) {
        return true;
    }
    if (!yyjson_is_int(val)) {
        error_out = std::format("field '{}' must be an integer", key);
        return false;
    }
    if (yyjson_is_uint(val)) {
        const uint64_t u = yyjson_get_uint(val);
        if (u > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
            error_out = std::format("field '{}' is out of int range", key);
            return false;
        }
        out = static_cast<int>(u);
        return true;
    }
    const int64_t s = yyjson_get_sint(val);
    if (s < std::numeric_limits<int>::min() ||
        s > std::numeric_limits<int>::max()) {
        error_out = std::format("field '{}' is out of int range", key);
        return false;
    }
    out = static_cast<int>(s);
    return true;
}

inline auto read_json_i64(yyjson_val* obj, const char* key, int64_t& out,
                          std::string& error_out) -> bool {
    yyjson_val* val = yyjson_obj_get(obj, key);
    if (!val) {
        return true;
    }
    if (!yyjson_is_int(val)) {
        error_out = std::format("field '{}' must be an integer", key);
        return false;
    }
    if (yyjson_is_uint(val)) {
        const uint64_t u = yyjson_get_uint(val);
        if (u > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            error_out = std::format("field '{}' is out of int64 range", key);
            return false;
        }
        out = static_cast<int64_t>(u);
        return true;
    }
    out = yyjson_get_sint(val);
    return true;
}

inline auto read_json_u64(yyjson_val* obj, const char* key, uint64_t& out,
                          std::string& error_out) -> bool {
    yyjson_val* val = yyjson_obj_get(obj, key);
    if (!val) {
        return true;
    }
    if (!yyjson_is_uint(val)) {
        error_out = std::format("field '{}' must be a non-negative integer", key);
        return false;
    }
    out = yyjson_get_uint(val);
    return true;
}

inline auto read_json_bool(yyjson_val* obj, const char* key, bool& out,
                           std::string& error_out) -> bool {
    yyjson_val* val = yyjson_obj_get(obj, key);
    if (!val) {
        return true;
    }
    if (!yyjson_is_bool(val)) {
        error_out = std::format("field '{}' must be a boolean", key);
        return false;
    }
    out = yyjson_get_bool(val);
    return true;
}

inline auto read_json_float(yyjson_val* obj, const char* key, float& out,
                            std::string& error_out) -> bool {
    yyjson_val* val = yyjson_obj_get(obj, key);
    if (!val) {
        return true;
    }
    if (!yyjson_is_num(val)) {
        error_out = std::format("field '{}' must be a number", key);
        return false;
    }
    out = static_cast<float>(yyjson_get_num(val));
    return true;
}

inline auto read_json_string(yyjson_val* obj, const char* key, std::string& out,
                             std::string& error_out) -> bool {
    yyjson_val* val = yyjson_obj_get(obj, key);
    if (!val) {
        return true;
    }
    if (!yyjson_is_str(val)) {
        error_out = std::format("field '{}' must be a string", key);
        return false;
    }
    out.assign(yyjson_get_str(val), yyjson_get_len(val));
    return true;
}

} // namespace upix::detail
