package("ncnn")
    set_homepage("https://github.com/Tencent/ncnn")
    set_description("High-performance neural network inference framework optimized for the mobile platform")
    set_license("BSD-3-Clause")

    add_urls("https://github.com/Tencent/ncnn/archive/refs/tags/$(version).tar.gz",
            "https://github.com/Tencent/ncnn.git", { submodules = false })

    add_versions("20260526", "da1ade826bc22858a9fb87ae052789bbd614d042b3ec2c22e6544ca83db6bc04")
    add_versions("20260113", "2fdc5c6e37f8552921a9daad498a1be54a6fa6edd32c1a9e3030b27fab253b47")
    add_versions("20250916", "7d463f1e5061facd02b8af5e792e059088695cdcfcc152c8f4892f6ffe5eab1a")
    add_versions("20250503", "3afea4cf092ce97d06305b72c6affbcfb3530f536ae8e81a4f22007d82b729e9")

    add_configs("vulkan",        {description = "Enable Vulkan support", default = false, type = "boolean"})
    add_configs("openmp",        {description = "Enable OpenMP support", default = true, type = "boolean"})
    add_configs("threads",       {description = "Enable threads support", default = true, type = "boolean"})
    add_configs("c_api",         {description = "Build ncnn with C api", default = false, type = "boolean"})
    add_configs("online_spirv",  {description = "Compile SPIR-V online with glslang", default = true, type = "boolean"})
    add_configs("skip_device_defines", {description = "Omit live GpuInfo macros from SPIR-V", default = false, type = "boolean"})
    add_configs("portable_coopmat_define", {description = "Define portable VK_KHR_cooperative_matrix macro under skip_device_defines", default = false, type = "boolean"})
    -- Bump overlay_rev whenever patches in on_install() change so xmake's
    -- package buildhash invalidates stale cached installs on CI (restore-keys)
    -- and persistent self-hosted runners (xmake hashes configs, not on_install).
    add_configs("overlay_rev",   {description = "Local ncnn overlay patch revision", default = "2", type = "string"})
    add_configs("portable_subgroup_define", {description = "Define portable NCNN_subgroup_ops macro from opt.use_subgroup_ops", default = false, type = "boolean"})
    -- x86 kernel dispatch variants: "auto" probes the build host's CPU and
    -- skips compiling variants it could never dispatch to (they are
    -- runtime-dispatched, so this is dead weight). Falls back to upstream
    -- defaults when the host cannot be probed, and is a no-op on non-x86.
    add_configs("x86_isa",      {description = "x86 kernel ISA set (auto = detect build host)", default = "auto", type = "string", values = {"auto", "all"}})

    add_configs("simpleomp",     {description = "Enable minimal openmp runtime emulation", default = false, type = "boolean"})
    add_configs("simpleocv",     {description = "Enable minimal opencv structure emulation", default = false, type = "boolean"})
    add_configs("simplestl",     {description = "Enable minimal cpp stl structure emulation", default = false, type = "boolean"})
    add_configs("simplemath",    {description = "Enable minimal cmath", default = false, type = "boolean"})

    add_configs("pixel",         {description = "Enable pixel convert and resize", default = true, type = "boolean"})
    add_configs("pixel_rotate",  {description = "Enable pixel rotate", default = true, type = "boolean"})
    add_configs("pixel_affine",  {description = "Enable pixel affine", default = true, type = "boolean"})
    add_configs("pixel_drawing", {description = "Enable pixel drawing", default = true, type = "boolean"})

    add_deps("cmake")

    add_includedirs("include/ncnn")

    if is_plat("android") then
        add_syslinks("android")
    end

    if on_check then
        on_check("android", function (package)
            local ndk = package:toolchain("ndk")
            local ndk_sdkver = ndk:config("ndk_sdkver")
            assert(ndk_sdkver and tonumber(ndk_sdkver) > 25, "package(ncnn): need ndk api level > 25")
        end)
    end

    on_load(function (package)
        local ncnn_ver = package:version()
        -- glslang-nihui releases normally mirror ncnn tags one-to-one. ncnn
        -- 20260526 never got a matching glslang-nihui release, but its glslang
        -- submodule is the exact commit xrepo's glslang-nihui 20260113 pins
        -- (fe88f421), so map it there instead of failing resolution.
        local glslang_versions = {["20260526"] = "20260113"}
        local glslang_ver = ncnn_ver and glslang_versions[tostring(ncnn_ver)] or ncnn_ver
        local glslang = "glslang-nihui" .. (glslang_ver and (" " .. glslang_ver) or "")
        local want_glslang = package:config("vulkan") and package:config("online_spirv")
        if want_glslang then
            package:add("deps", glslang)
        end
        if package:config("vulkan") then
            if package:is_plat("macosx", "iphoneos") then
                local vk_driver
                if ncnn_ver and ncnn_ver:ge("20260113") then
                    local icd = os.getenv("VK_ICD_FILENAMES")
                    local ncnn_vk_driver = os.getenv("NCNN_VULKAN_DRIVER")
                    if icd then
                        package:addenv("VK_ICD_FILENAMES", icd)
                        wprint("package(ncnn): Environment variable '%s' detected. If ncnn fails to build, please unset this variable and retry.", "VK_ICD_FILENAMES")
                    end
                    if ncnn_vk_driver then
                        package:addenv("NCNN_VULKAN_DRIVER", ncnn_vk_driver)
                        wprint("package(ncnn): Environment variable '%s' detected. If ncnn fails to build, please unset this variable and retry.", "NCNN_VULKAN_DRIVER")
                    end
                    vk_driver = icd or ncnn_vk_driver
                end
                package:add("deps", "moltenvk", {configs = {vk_driver = vk_driver}})
                package:add("frameworks", "Metal", "Foundation", "QuartzCore", "CoreGraphics", "IOSurface")
                if package:is_plat("macosx") then
                    package:add("frameworks", "IOKit", "AppKit")
                else
                    package:add("frameworks", "UIKit")
                end
            end
        end

        if package:is_plat("linux", "bsd") and package:config("threads") then
            package:add("syslinks", "pthread")
        end

        if package:config("openmp") and not package:config("simpleomp") then
            if package:is_plat("mingw", "msys") and not is_subhost("macosx") then
                package:add("ldflags", "-fopenmp")
            end
            if package:is_plat("linux", "macosx", "cross", "android", "mingw", "msys", "bsd") then
                package:add("deps", "libomp")
            end
        end
        if package:config("simpleomp") then
            package:config_set("openmp", true)
        end
    end)

    on_install(function (package)
        local function must_replace(path, old, new)
            local ok = io.replace(path, old, new, {plain = true})
            assert(ok, "ncnn overlay failed to patch " .. path)
        end

        must_replace("CMakeLists.txt",
            'option(NCNN_VULKAN "vulkan compute support" OFF)',
            'option(NCNN_VULKAN "vulkan compute support" OFF)\noption(NCNN_ONLINE_SPIRV "compile spirv online via glslang" ON)\noption(NCNN_SKIP_DEVICE_DEFINES "omit live GpuInfo macros from spirv compile" OFF)\noption(NCNN_PORTABLE_COOPMAT_DEFINE "define portable VK_KHR_cooperative_matrix macro under skip_device_defines" OFF)\noption(NCNN_PORTABLE_SUBGROUP_DEFINE "define portable NCNN_subgroup_ops macro from opt.use_subgroup_ops" OFF)')
        must_replace("CMakeLists.txt",
            "if(NCNN_VULKAN)\n    if(NCNN_SYSTEM_GLSLANG)",
            "if(NCNN_VULKAN AND NCNN_ONLINE_SPIRV)\n    if(NCNN_SYSTEM_GLSLANG)")
        must_replace("src/platform.h.in",
            "#cmakedefine01 NCNN_VULKAN",
            "#cmakedefine01 NCNN_VULKAN\n#cmakedefine01 NCNN_ONLINE_SPIRV\n#cmakedefine01 NCNN_SKIP_DEVICE_DEFINES\n#cmakedefine01 NCNN_PORTABLE_COOPMAT_DEFINE\n#cmakedefine01 NCNN_PORTABLE_SUBGROUP_DEFINE")
        must_replace("src/CMakeLists.txt",
[[    # link in-house glslang
    target_include_directories(ncnn PRIVATE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../>)
    target_link_libraries(ncnn PRIVATE glslang SPIRV)
endif()]],
[[    if(NCNN_ONLINE_SPIRV)
        # link in-house glslang
        target_include_directories(ncnn PRIVATE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../>)
        target_link_libraries(ncnn PRIVATE glslang SPIRV)
    endif()
endif()]])

        must_replace("src/gpu.h",
[[// online spirv compilation
NCNN_EXPORT int compile_spirv_module(const char* comp_string, const Option& opt, std::vector<uint32_t>& spirv);
NCNN_EXPORT int compile_spirv_module(const char* comp_data, int comp_data_size, const Option& opt, std::vector<uint32_t>& spirv);
NCNN_EXPORT int compile_spirv_module(int shader_type_index, const Option& opt, std::vector<uint32_t>& spirv);]],
[[// online spirv compilation
NCNN_EXPORT int compile_spirv_module(const char* comp_string, const Option& opt, std::vector<uint32_t>& spirv);
NCNN_EXPORT int compile_spirv_module(const char* comp_data, int comp_data_size, const Option& opt, std::vector<uint32_t>& spirv);
NCNN_EXPORT int compile_spirv_module(int shader_type_index, const Option& opt, std::vector<uint32_t>& spirv);
NCNN_EXPORT int get_layer_shader_registry_entry_count();
NCNN_EXPORT void set_compile_spirv_module_lookup(
    int (*index_fn)(int shader_type_index, const Option& opt, std::vector<uint32_t>& spirv),
    int (*source_fn)(const char* comp_data, int comp_data_size, const Option& opt, std::vector<uint32_t>& spirv));]])

        must_replace("src/gpu.cpp",
[[#include "glslang/SPIRV/GlslangToSpv.h"
#if NCNN_SYSTEM_GLSLANG
#include "glslang/Public/ShaderLang.h"
#else
#include "glslang/glslang/Public/ShaderLang.h"
#endif]],
[[#if NCNN_ONLINE_SPIRV
#include "glslang/SPIRV/GlslangToSpv.h"
#if NCNN_SYSTEM_GLSLANG
#include "glslang/Public/ShaderLang.h"
#else
#include "glslang/glslang/Public/ShaderLang.h"
#endif
#endif]])

        must_replace("src/gpu.cpp",
[[static const int layer_shader_registry_entry_count = sizeof(layer_shader_registry) / sizeof(layer_shader_registry_entry);]],
[[static const int layer_shader_registry_entry_count = sizeof(layer_shader_registry) / sizeof(layer_shader_registry_entry);

int get_layer_shader_registry_entry_count()
{
    return layer_shader_registry_entry_count;
}

static int (*g_compile_spirv_index_lookup)(int, const Option&, std::vector<uint32_t>&) = 0;
static int (*g_compile_spirv_source_lookup)(const char*, int, const Option&, std::vector<uint32_t>&) = 0;

void set_compile_spirv_module_lookup(
    int (*index_fn)(int, const Option&, std::vector<uint32_t>&),
    int (*source_fn)(const char*, int, const Option&, std::vector<uint32_t>&))
{
    g_compile_spirv_index_lookup = index_fn;
    g_compile_spirv_source_lookup = source_fn;
}]])

        must_replace("src/gpu.cpp",
            "    g_instance.glslang_initialized = glslang::InitializeProcess();",
[[#if NCNN_ONLINE_SPIRV
    g_instance.glslang_initialized = glslang::InitializeProcess();
#else
    g_instance.glslang_initialized = false;
#endif]])
        must_replace("src/gpu.cpp",
[[    if (g_instance.glslang_initialized)
    {
        glslang::FinalizeProcess();
        g_instance.glslang_initialized = false;
    }]],
[[#if NCNN_ONLINE_SPIRV
    if (g_instance.glslang_initialized)
    {
        glslang::FinalizeProcess();
        g_instance.glslang_initialized = false;
    }
#endif]])

        must_replace("src/gpu.cpp",
[[static TBuiltInResource get_default_TBuiltInResource()]],
[[#if NCNN_ONLINE_SPIRV
static TBuiltInResource get_default_TBuiltInResource()]])

        must_replace("src/gpu.cpp",
[[int compile_spirv_module(const char* comp_string, const Option& opt, std::vector<uint32_t>& spirv)
{
    // -1 for omitting the tail '\0'
    int length = strlen(comp_string) - 1;
    return compile_spirv_module(comp_string, length, opt, spirv);
}]],
[[#endif // NCNN_ONLINE_SPIRV

int compile_spirv_module(const char* comp_string, const Option& opt, std::vector<uint32_t>& spirv)
{
    // -1 for omitting the tail '\0'
    int length = strlen(comp_string) - 1;
    return compile_spirv_module(comp_string, length, opt, spirv);
}]])

        must_replace("src/gpu.cpp",
[[int compile_spirv_module(const char* comp_data, int comp_data_size, const Option& opt, std::vector<uint32_t>& spirv)
{
    DefinitionCollector custom_defines;]],
[[int compile_spirv_module(const char* comp_data, int comp_data_size, const Option& opt, std::vector<uint32_t>& spirv)
{
    if (g_compile_spirv_source_lookup)
    {
        int ret = g_compile_spirv_source_lookup(comp_data, comp_data_size, opt, spirv);
        if (ret == 0)
            return 0;
    }
#if !NCNN_ONLINE_SPIRV
    (void)comp_data;
    (void)comp_data_size;
    (void)opt;
    (void)spirv;
    return -1;
#else
    DefinitionCollector custom_defines;]])

        -- Upstream uses uint64_t + pack64(halfBitsToUint16(...)) for lfpvec4
        -- when fp16_storage + fp16_arithmetic are enabled without fp16_uniform,
        -- which requires shaderInt64/shaderInt16 extensions and breaks frozen
        -- SPIR-V compilation of local-memory pack4 shaders. Use portable uvec2
        -- + packFloat2x16/unpackFloat2x16 instead (only requires
        -- GL_EXT_shader_explicit_arithmetic_types_float16, already enabled
        -- whenever opt.use_fp16_arithmetic is true).
        must_replace("src/gpu.cpp",
[[    else if (opt.use_fp16_storage && opt.use_fp16_arithmetic)
    {
        custom_defines.append("lfp", "float");
        custom_defines.append("lfpvec4", "uint64_t");
    }]],
[[    else if (opt.use_fp16_storage && opt.use_fp16_arithmetic)
    {
        custom_defines.append("lfp", "float");
        custom_defines.append("lfpvec4", "uvec2");
    }]])

        must_replace("src/gpu.cpp",
[[    else if (opt.use_fp16_storage && opt.use_fp16_arithmetic)
    {
        custom_defines.append("buffer_sm1(buf,i)", "float(buf[i])");
        custom_defines.append("buffer_sm4(buf,i)", "pack64(halfBitsToUint16(buf[i]))");

        custom_defines.append("lfp2afp(v)", "float16_t(v)");
        custom_defines.append("afp2lfp(v)", "float(v)");
        custom_defines.append("lfp2afpvec4(v)", "uint16BitsToHalf(unpack16(v))");
        custom_defines.append("afp2lfpvec4(v)", "pack64(halfBitsToUint16(v))");
    }]],
[[    else if (opt.use_fp16_storage && opt.use_fp16_arithmetic)
    {
        custom_defines.append("buffer_sm1(buf,i)", "float(buf[i])");
        custom_defines.append("buffer_sm4(buf,i)", "uvec2(packFloat2x16(buf[i].rg),packFloat2x16(buf[i].ba))");

        custom_defines.append("lfp2afp(v)", "float16_t(v)");
        custom_defines.append("afp2lfp(v)", "float(v)");
        custom_defines.append("lfp2afpvec4(v)", "f16vec4(unpackFloat2x16(v.x),unpackFloat2x16(v.y))");
        custom_defines.append("afp2lfpvec4(v)", "uvec2(packFloat2x16(v.rg),packFloat2x16(v.ba))");
    }]])

        must_replace("src/gpu.cpp",
[[    // fill device macros
    {]],
[[#if NCNN_PORTABLE_SUBGROUP_DEFINE
    if (opt.use_subgroup_ops)
    {
        custom_defines.append("NCNN_subgroup_ops", 1);
    }
#endif

#if NCNN_SKIP_DEVICE_DEFINES
#if NCNN_PORTABLE_COOPMAT_DEFINE
    if (opt.use_cooperative_matrix)
    {
        device_defines.append("VK_KHR_cooperative_matrix", 1);
    }
#endif
#else
    // fill device macros
    {]])

        must_replace("src/gpu.cpp",
[[#undef DD_APPEND_PROPERTY
    }

    std::string define_macro_data;]],
[[#undef DD_APPEND_PROPERTY
    }
#endif // NCNN_SKIP_DEVICE_DEFINES

    std::string define_macro_data;]])

        must_replace("src/gpu.cpp",
[[    return compile_success ? 0 : -1;
}

int compile_spirv_module(int shader_type_index, const Option& opt, std::vector<uint32_t>& spirv)
]],
[[    return compile_success ? 0 : -1;
#endif
}

int compile_spirv_module(int shader_type_index, const Option& opt, std::vector<uint32_t>& spirv)
]])

        must_replace("src/gpu.cpp",
[[int compile_spirv_module(int shader_type_index, const Option& opt, std::vector<uint32_t>& spirv)
{
    if (shader_type_index < 0 || shader_type_index >= layer_shader_registry_entry_count)
    {
        NCNN_LOGE("no such shader module %d", shader_type_index);
        return -1;
    }]],
[[int compile_spirv_module(int shader_type_index, const Option& opt, std::vector<uint32_t>& spirv)
{
    if (g_compile_spirv_index_lookup)
    {
        int ret = g_compile_spirv_index_lookup(shader_type_index, opt, spirv);
        if (ret == 0)
            return 0;
    }
#if !NCNN_ONLINE_SPIRV
    (void)opt;
    (void)spirv;
    return -1;
#endif
    if (shader_type_index < 0 || shader_type_index >= layer_shader_registry_entry_count)
    {
        NCNN_LOGE("no such shader module %d", shader_type_index);
        return -1;
    }]])

        -- vkCreateBuffer/vkCreateImage OOM returns a null handle; the fastMalloc
        -- sites below fed it straight into vkGet*MemoryRequirements, which the
        -- Adreno driver dereferences → SIGSEGV instead of a clean error return.
        must_replace("src/allocator.cpp",
[[    block->buffer = create_buffer(new_block_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    block->offset = 0;]],
[[    block->buffer = create_buffer(new_block_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!block->buffer)
    {
        delete block;
        return 0;
    }
    block->offset = 0;]])
        must_replace("src/allocator.cpp",
[[    block->buffer = create_buffer(new_block_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    block->offset = 0;]],
[[    block->buffer = create_buffer(new_block_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!block->buffer)
    {
        delete block;
        return 0;
    }
    block->offset = 0;]])
        must_replace("src/allocator.cpp",
[[    ptr->buffer = create_buffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    ptr->offset = 0;]],
[[    ptr->buffer = create_buffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!ptr->buffer)
    {
        delete ptr;
        return 0;
    }
    ptr->offset = 0;]])
        must_replace("src/allocator.cpp",
[[    ptr->buffer = create_buffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    ptr->offset = 0;]],
[[    ptr->buffer = create_buffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!ptr->buffer)
    {
        delete ptr;
        return 0;
    }
    ptr->offset = 0;]])
        must_replace("src/allocator.cpp",
[[    ptr->image = create_image(width, height, depth, format, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    ptr->width = width;]],
[[    ptr->image = create_image(width, height, depth, format, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (!ptr->image)
    {
        delete ptr;
        return 0;
    }

    ptr->width = width;]])
        must_replace("src/allocator.cpp",
[[    ptr->image = create_image(width, height, depth, format, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    ptr->width = width;]],
[[    ptr->image = create_image(width, height, depth, format, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (!ptr->image)
    {
        delete ptr;
        return 0;
    }

    ptr->width = width;]])

        local moltenvk = package:dep("moltenvk")
        if moltenvk and not moltenvk:config("shared") then
            io.replace("src/CMakeLists.txt", "if(NOT NCNN_SHARED_LIB AND APPLE)", "if(APPLE)", {plain = true})
            io.replace("src/CMakeLists.txt", "                if(NOT NCNN_SHARED_LIB)", "                if(1)", {plain = true})
        end
        if package:config("simpleomp") and package:is_plat("windows", "mingw") then
            -- ncnn's upstream simpleomp hardcodes pthread_once_t and -lpthread even
            -- though platform.h omits <pthread.h> on _WIN32 (and zigcc ships no
            -- winpthreads). Bridge via native Win32 InitOnceExecuteOnce instead.
            must_replace("src/CMakeLists.txt",
[[    if(NCNN_SIMPLEOMP OR NCNN_SIMPLESTL)
        target_link_libraries(ncnn PUBLIC pthread)
    endif()]],
[[    if(NCNN_SIMPLEOMP OR NCNN_SIMPLESTL)
        if(NOT WIN32)
            target_link_libraries(ncnn PUBLIC pthread)
        endif()
    endif()]])
            must_replace("src/simpleomp.cpp",
[[#ifdef __cplusplus
} // extern "C"
#endif

namespace ncnn {]],
[[#ifdef __cplusplus
} // extern "C"
#endif

#if defined _WIN32
static BOOL CALLBACK ncnn_init_kmp_once(PINIT_ONCE, PVOID, PVOID*)
{
    init_g_kmp_global();
    return TRUE;
}
#endif

namespace ncnn {]])
            must_replace("src/simpleomp.cpp",
[[    void try_init()
    {
        pthread_once(&is_initialized, init_g_kmp_global);
    }

public:
    static pthread_once_t is_initialized;]],
[[    void try_init()
    {
#if defined _WIN32
        InitOnceExecuteOnce(&is_initialized, ncnn_init_kmp_once, 0, 0);
#else
        pthread_once(&is_initialized, init_g_kmp_global);
#endif
    }

public:
#if defined _WIN32
    static INIT_ONCE is_initialized;
#else
    static pthread_once_t is_initialized;
#endif]])
            must_replace("src/simpleomp.cpp",
"pthread_once_t ncnn::KMPGlobal::is_initialized = PTHREAD_ONCE_INIT;",
[[#if defined _WIN32
INIT_ONCE ncnn::KMPGlobal::is_initialized = INIT_ONCE_STATIC_INIT;
#else
pthread_once_t ncnn::KMPGlobal::is_initialized = PTHREAD_ONCE_INIT;
#endif]])
        end
        local configs = {
            "-DNCNN_BUILD_EXAMPLES=OFF",
            "-DNCNN_BUILD_TOOLS=OFF",
            "-DNCNN_BUILD_BENCHMARK=OFF",
            "-DNCNN_BUILD_TESTS=OFF",
            "-DNCNN_PYTHON=OFF",
            "-DNCNN_SYSTEM_GLSLANG=ON",
        }
        table.insert(configs, "-DCMAKE_BUILD_TYPE=" .. (package:is_debug() and "Debug" or "Release"))
        table.insert(configs, "-DNCNN_SHARED_LIB=" .. (package:config("shared") and "ON" or "OFF"))
        table.insert(configs, "-DNCNN_VULKAN=" .. (package:config("vulkan") and "ON" or "OFF"))
        table.insert(configs, "-DNCNN_ONLINE_SPIRV=" .. ((package:config("vulkan") and package:config("online_spirv")) and "ON" or "OFF"))
        table.insert(configs, "-DNCNN_SKIP_DEVICE_DEFINES=" .. (package:config("skip_device_defines") and "ON" or "OFF"))
        table.insert(configs, "-DNCNN_PORTABLE_COOPMAT_DEFINE=" .. (package:config("portable_coopmat_define") and "ON" or "OFF"))
        table.insert(configs, "-DNCNN_PORTABLE_SUBGROUP_DEFINE=" .. (package:config("portable_subgroup_define") and "ON" or "OFF"))
        if package:config("x86_isa") == "auto" and os.host() == "linux"
                and package:is_plat("linux") and package:is_arch("x86_64", "x64") and not package:is_cross() then
            -- try's return protocol differs between scopes; assign via closure.
            local flags
            try {
                function ()
                    flags = os.iorun("grep -m1 '^flags' /proc/cpuinfo")
                end,
                catch {
                    function () flags = nil end
                }
            }
            if type(flags) == "string" then
                local padded = " " .. flags:gsub("%s+", " ") .. " "
                local function has(flag)
                    return padded:find(" " .. flag .. " ", 1, true) ~= nil
                end
                local avx512 = has("avx2") and has("fma")
                        and has("avx512f") and has("avx512cd")
                        and has("avx512bw") and has("avx512dq") and has("avx512vl")
                table.insert(configs, "-DNCNN_AVX512=" .. (avx512 and "ON" or "OFF"))
                table.insert(configs, "-DNCNN_XOP=" .. (has("xop") and "ON" or "OFF"))
            end
        end
        table.insert(configs, "-DNCNN_OPENMP=" .. (package:config("openmp") and "ON" or "OFF"))
        table.insert(configs, "-DNCNN_THREADS=" .. (package:config("threads") and "ON" or "OFF"))
        table.insert(configs, "-DNCNN_C_API=" .. (package:config("c_api") and "ON" or "OFF"))
        table.insert(configs, "-DNCNN_SIMPLEOMP=" .. (package:config("simpleomp") and "ON" or "OFF"))
        table.insert(configs, "-DNCNN_SIMPLEOCV=" .. (package:config("simpleocv") and "ON" or "OFF"))
        table.insert(configs, "-DNCNN_SIMPLESTL=" .. (package:config("simplestl") and "ON" or "OFF"))
        table.insert(configs, "-DNCNN_SIMPLEMATH=" .. (package:config("simplemath") and "ON" or "OFF"))
        table.insert(configs, "-DNCNN_PIXEL=" .. (package:config("pixel") and "ON" or "OFF"))
        table.insert(configs, "-DNCNN_PIXEL_ROTATE=" .. (package:config("pixel_rotate") and "ON" or "OFF"))
        table.insert(configs, "-DNCNN_PIXEL_AFFINE=" .. (package:config("pixel_affine") and "ON" or "OFF"))
        table.insert(configs, "-DNCNN_PIXEL_DRAWING=" .. (package:config("pixel_drawing") and "ON" or "OFF"))
        if package:config("vulkan") then
            table.insert(configs, "-DCMAKE_CXX_STANDARD=11")
            if package:version() and package:version():lt("20260113") and moltenvk then
                table.insert(configs, "-DVulkan_LIBRARY=" .. path.join(moltenvk:installdir("lib"), "libMoltenVK." .. (moltenvk:config("shared") and "dylib" or "a")))
            end
        end
        import("package.tools.cmake").install(package, configs)
    end)

    on_test(function (package)
        if not package:config("c_api") then
            assert(package:check_cxxsnippets({test = [[
                #include <net.h>
                void test() {
                    ncnn::Net net;
                    net.load_param("model.param");
                }
            ]]}, {configs = package:config("vulkan") and {languages = "c++11"} or {}}))
        else
            assert(package:check_csnippets({test = [[
                #include <c_api.h>
                void test() {
                    const char* ver = ncnn_version();
                }
            ]]}))
        end
    end)
