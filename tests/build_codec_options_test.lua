-- From MiniRTC: xmake lua -P . tests/build_codec_options_test.lua macosx arm64 false
-- Resolve the actual build graph without downloading or compiling dependencies.
function main(plat, arch, enable_aom, enable_vaapi)
    import("core.project.config")
    import("core.project.project")
    config.load()
    config.set("plat", plat, {force = true})
    config.set("arch", arch, {force = true})
    config.set("USE_CUDA", false, {force = true})
    config.set("MINIRTC_ENABLE_AOM", enable_aom == "true", {force = true})
    config.set("MINIRTC_ENABLE_VAAPI", enable_vaapi == "true", {force = true})
    local expect_vaapi = enable_vaapi == "true" and plat == "linux" and arch == "x86_64"
    local targets = project.targets()
    local media = targets.media
    local aom_count = 0
    local svt, dav1d, vaapi = false, false, false
    for _, file in ipairs(media:sourcefiles()) do
        if file:find("/aom/", 1, true) then aom_count = aom_count + 1 end
        if file:endswith("vaapi_video_encoder.cpp") then vaapi = true end
        if file:endswith("svt_av1_encoder.cpp") then svt = true end
        if file:endswith("dav1d_av1_decoder.cpp") then dav1d = true end
    end
    assert(svt and dav1d, "default AV1 codecs must remain available")
    assert(vaapi == expect_vaapi, "incorrect VA-API source selection")
    assert(aom_count == (enable_aom == "true" and 2 or 0), "incorrect AOM sources")
    for _, name in ipairs({"media", "minirtc"}) do
        local packages = table.wrap(targets[name]:get("packages"))
        for _, package in ipairs({"minirtc-vaapi-avcodec", "minirtc-vaapi-avutil"}) do
            assert(table.contains(packages, package) == expect_vaapi,
                "incorrect VA-API dependency on " .. name)
        end
        assert(table.contains(packages, "aom") ==
            (enable_aom == "true"), "incorrect AOM dependency on " .. name)
    end
    print("Codec build options passed: %s/%s aom=%s vaapi=%s",
        plat, arch, enable_aom, tostring(expect_vaapi))
end
