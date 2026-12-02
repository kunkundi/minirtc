# AMD AMF headers

The Windows x64 H.264 fallback builds with AMF 1.5.3 headers. When the driver reports its runtime version, the backend accepts 1.4.35 or later and requests the lower of that version and the SDK version. Drivers must also support the required H.264 properties. If the version query is unavailable, initialization requests the build SDK version. Set `--MINIRTC_ENABLE_AMF=false` to omit the backend.

The 23 files under `include/` are the transitive includes of `core/Factory.h`, `core/Version.h` and `components/VideoEncoderVCE.h` from [AMD AMF commit 57ee0cf](https://github.com/GPUOpen-LibrariesAndSDKs/AMF/tree/57ee0cfb0e1a08d9041f77435653794c1b012be0/amf/public/include). They are copied verbatim. The upstream notices are in [LICENSE.txt](LICENSE.txt).
