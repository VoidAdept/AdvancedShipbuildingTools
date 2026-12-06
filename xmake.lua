-- Advanced Shipbuilding Tools - SFSE plugin for Starfield 1.16.244 / SFSE 0.2.21
--
--   pwsh ./setup.ps1                      (once: fetches pinned CommonLibSF + SFSE-MCP into lib/)
--   xmake f -m releasedbg -y --deploy="<mod folder>"   (optional: copy each build into a mod manager folder)
--   xmake                                 (builds, stages into dist/, copies dist/ into --deploy)
--   xmake run ast-tests                   (core unit tests)

set_xmakever("3.0.0")
set_policy("package.requires_lock", false)
includes("lib/commonlibsf")

-- CommonLib's own post-build deployment must never write into a live game folder; we deploy below.
rule("commonlib.plugin", function()
    after_build(function() end)
end)

option("deploy", function()
    set_default("")
    set_showmenu(true)
    set_description("Mod manager folder to copy the built mod into (e.g. an MO2 mod folder); empty: dist/ only")
end)

local name = "Advanced Shipbuilding Tools"
local dll = "AdvancedShipbuildingTools"
local version = "0.1.2"

set_project(name)
set_version(version)
set_license("GPL-3.0-or-later")  -- with the modding and linking exceptions: see COPYING and EXCEPTIONS
set_languages("c++23")
set_encodings("utf-8")
set_warnings("allextra")
add_rules("mode.debug", "mode.release", "mode.releasedbg")
add_rules("plugin.vsxmake.autoupdate")

-- Reading the game's own UI font (Interface/fonts_en.swf from the interface archive)
add_requires("zlib", "lz4")

target(dll, function()
    add_rules("commonlibsf.plugin", {
        name = name,
        author = "Void",
        description = "Ship builder tools: free part rotation, snapping to turned parts and part selection",
        options = { address_library = true, layout_dependent = true }
    })
    set_version(version)
    add_options("deploy")
    set_pcxxheader("src/PCH.h")
    add_files("src/**.cpp")
    add_headerfiles("src/**.h")
    add_includedirs("src", "lib/sfse-mcp/include", "lib/sfse-mcp/lib/clib-utils-qtr/include")
    add_defines("NOMINMAX", "WIN32_LEAN_AND_MEAN", "_SILENCE_CXX23_ALIGNED_STORAGE_DEPRECATION_WARNING")
    add_packages("zlib", "lz4")
    add_syslinks("user32", "crypt32", "wintrust", "shell32", "ole32")
    if is_mode("release", "releasedbg") then
        add_shflags("/OPT:REF", "/OPT:ICF", { force = true })
    end

    after_build(function(target)
        local root = path.join(os.projectdir(), "dist")
        local plugins = path.join(root, "SFSE", "Plugins")
        os.tryrm(root)
        os.mkdir(plugins)
        local dllfile = path.absolute(target:targetfile(), os.projectdir())
        cprint("target file: %s (exists: %s)", dllfile, tostring(os.isfile(dllfile)))
        os.cp(dllfile, plugins)
        local pdb = path.absolute(path.join(target:targetdir(), target:basename() .. ".pdb"), os.projectdir())
        if os.isfile(pdb) then
            os.cp(pdb, plugins)
        end
        local data = path.join(os.projectdir(), "data")
        os.cp(path.join(data, "**"), root, { rootdir = data })
        cprint("${green}staged${clear} %s", root)

        local deploy = get_config("deploy")
        if deploy and deploy ~= "" then
            os.mkdir(deploy)
            -- Never overwrite the user's tuned INI once it exists in the mod folder.
            local ini = path.join("SFSE", "Plugins", "AdvancedShipbuildingTools.ini")
            for _, file in ipairs(os.files(path.join(root, "**"))) do
                local rel = path.relative(file, root)
                local dst = path.join(deploy, rel)
                if rel ~= ini or not os.isfile(dst) then
                    os.mkdir(path.directory(dst))
                    os.cp(file, dst)
                end
            end
            cprint("${green}deployed${clear} to %s", deploy)
        end
    end)
end)

target("ast-tests", function()
    set_kind("binary")
    set_default(false)
    add_files("tests/CoreTests.cpp", "src/core/Gizmo.cpp", "src/core/Panel.cpp")
    add_includedirs("src")
end)
