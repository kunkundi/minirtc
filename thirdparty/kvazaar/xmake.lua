package("kvazaar")
    set_homepage("https://github.com/ultravideo/kvazaar")
    set_description("Low-delay HEVC software encoder for desktop fallback")
    set_license("BSD-3-Clause")
    add_urls("https://codeload.github.com/ultravideo/kvazaar/tar.gz/refs/tags/$(version)",
             {filename = "kvazaar-$(version).tar.gz"})
    add_versions("v2.3.2", "ddd0038696631ca5368d8e40efee36d2bbb805854b9b1dda8b12ea9b397ea951")
    add_patches("v2.3.2", path.join(os.scriptdir(), "kvazaar_dispatch_once.patch"),
        "cd9f8c7b51586382c67eee98d7d7c5ad7ba9b5f987dec3c22d4adbaf9e3dd736")
    add_deps("cmake~host >=3.25", {host = true})
    if is_plat("linux") then
        add_syslinks("m", "pthread")
    end
    add_defines("KVZ_STATIC_LIB")
    add_configs("dispatch_revision", {description = "Initialize shared 8-bit SIMD dispatch once",
        default = "2", type = "string", readonly = true})

    on_install("linux", "macosx", "windows", function (package)
        import("package.tools.cmake").install(package, {
            "-DBUILD_SHARED_LIBS=OFF", "-DBUILD_TESTS=OFF",
            "-DBUILD_KVAZAAR_BINARY=OFF", "-DUSE_CRYPTO=OFF"
        })
        local licenses = package:installdir("share/licenses/kvazaar")
        os.cp("LICENSE", path.join(licenses, "LICENSE"))
        if package:is_plat("windows") then
            os.cp("src/threadwrapper/LICENSE", path.join(licenses, "ThreadWrapper-LICENSE"))
            local notice = assert(io.readfile("src/extras/getopt.c"):match("^/%*.-%*/"))
            io.writefile(path.join(licenses, "getopt-LICENSE"), notice)
        end
    end)

    on_test(function (package)
        assert(package:has_cfuncs("kvz_api_get", {includes = "kvazaar.h"}))
    end)
package_end()
