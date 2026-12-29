package("kvazaar")
    set_homepage("https://github.com/ultravideo/kvazaar")
    set_description("Low-delay HEVC software encoder for Linux VA-API fallback")
    set_license("BSD-3-Clause")
    add_urls("https://codeload.github.com/ultravideo/kvazaar/tar.gz/refs/tags/$(version)",
             {filename = "kvazaar-$(version).tar.gz"})
    add_versions("v2.3.2", "ddd0038696631ca5368d8e40efee36d2bbb805854b9b1dda8b12ea9b397ea951")
    add_patches("v2.3.2", path.join(os.scriptdir(), "kvazaar_dispatch_once.patch"),
        "7004ef8b294e8b2ff8208979068d12865cfc98532c4cfc96677c43ea55f15baf")
    add_deps("cmake~host >=3.25", {host = true})
    add_syslinks("m", "pthread")
    add_defines("KVZ_STATIC_LIB")
    add_configs("dispatch_revision", {description = "Initialize shared 8-bit SIMD dispatch once",
        default = "1", type = "string", readonly = true})

    on_install("linux", function (package)
        import("package.tools.cmake").install(package, {
            "-DBUILD_SHARED_LIBS=OFF", "-DBUILD_TESTS=OFF",
            "-DBUILD_KVAZAAR_BINARY=OFF", "-DUSE_CRYPTO=OFF"
        })
        os.cp("LICENSE", package:installdir("share/licenses/kvazaar") .. "/")
    end)

    on_test(function (package)
        assert(package:has_cfuncs("kvz_api_get", {includes = "kvazaar.h"}))
    end)
package_end()
