set_xmakever("3.0.0")
set_allowedplats("windows")
set_allowedarchs("windows|x64")
add_rules("mode.debug", "mode.release")

add_repositories("levimc-repo https://github.com/LiteLDev/xmake-repo.git")
local levilamina_version = get_config("levilamina_version") or "26.60.8"
add_requires("levilamina " .. levilamina_version, {configs = {target_type = "server"}})
add_requires("levibuildscript 0.6.1")

option("levilamina_version")
    set_default("26.60.8")
    set_showmenu(true)
    set_description("Exact LeviLamina 26.60.x server SDK version")
option_end()

if not has_config("vs_runtime") then
    set_runtimes("MD")
end

local mod_version = "0.2.0"

target("TridentAnchor")
    set_kind("shared")
    set_version(mod_version)
    set_languages("c++20")
    set_symbols("debug")
    set_toolchains("clang-cl")
    set_exceptions("none")
    add_defines("NOMINMAX", "UNICODE", "_HAS_CXX23=1")
    add_cxflags("/EHa", "/utf-8", "/W4")
    add_cxflags(
        "/EHs",
        "-Wno-microsoft-cast",
        "-Wno-invalid-offsetof",
        "-Wno-c++2b-extensions",
        "-Wno-microsoft-include",
        "-Wno-overloaded-virtual",
        "-Wno-ignored-qualifiers",
        "-Wno-missing-field-initializers",
        "-Wno-potentially-evaluated-expression",
        "-Wno-pragma-system-header-outside-header",
        {tools = {"clang_cl"}}
    )
    add_rules("@levibuildscript/linkrule")
    add_rules("@levibuildscript/modpacker", {modVersion = mod_version})
    add_packages("levilamina")
    add_files("src/*.cpp")
    on_load(function (target)
        local sdk = target:pkg("levilamina")
        local version = sdk and sdk:get("version")
        if not version or version:gsub("^v", "") ~= levilamina_version
                or not levilamina_version:match("^26%.60%.%d+$") then
            raise("TridentAnchor requires the exact 26.60.x SDK selected with --levilamina_version")
        end
        target:add("defines", 'TRIDENT_ANCHOR_LEVILAMINA_VERSION="' .. levilamina_version .. '"')
    end)
