// HLSL to SPIR-V with DXC (the Vulkan SDK's dxcompiler library), for the Vulkan renderer (gpu/vulkan.cpp). A file of
// its own: DXC's Windows type layer (WinAdapter.h) and the SDL host's Win32 names (windows.h here) cannot meet.
#include <dxc/dxcapi.h>

#include <mutex>
#include <string>
#include <vector>

namespace gpu {

// entry and profile as D3DCompile takes them ("vs_5_0"): compiled as shader model 6.0 under HLSL 2018 rules (the
// Direct3D backends compile with D3DCompile, which these sources were written for). The registers become bindings of
// one descriptor set: b at 0, t at 8, s at 16 (gpu/vulkan.cpp's layout).
bool HlslToSpirv(const std::string& src, const char* entry, const char* profile, std::vector<uint32_t>& out,
                 std::string& error) {
    static std::mutex lock;  // one compiler, used from the render thread and the title's
    static CComPtr<IDxcUtils> utils;
    static CComPtr<IDxcCompiler3> compiler;
    std::lock_guard<std::mutex> guard(lock);
    if (!compiler) {
        if (FAILED(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) ||
            FAILED(DxcCreateInstance(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))) {
            error = "the DXC library could not start";
            return false;
        }
    }
    std::string p = profile;
    if (p.size() >= 6) p = p.substr(0, 3) + "6_0";  // vs_5_0 -> vs_6_0
    std::wstring wentry(entry, entry + std::char_traits<char>::length(entry)), wprofile(p.begin(), p.end());
    std::vector<const wchar_t*> args = {L"-E", wentry.c_str(), L"-T", wprofile.c_str(), L"-spirv", L"-HV", L"2018",
                                        L"-fspv-target-env=vulkan1.2", L"-fvk-b-shift", L"0", L"0", L"-fvk-t-shift",
                                        L"8", L"0", L"-fvk-s-shift", L"16", L"0", L"-O3", L"-Wno-everything"};
    DxcBuffer buf{src.data(), src.size(), DXC_CP_UTF8};
    CComPtr<IDxcResult> result;
    if (FAILED(compiler->Compile(&buf, args.data(), uint32_t(args.size()), nullptr, IID_PPV_ARGS(&result))) || !result) {
        error = "DXC did not run";
        return false;
    }
    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    if (FAILED(status)) {
        CComPtr<IDxcBlobUtf8> errors;
        result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr);
        error = errors && errors->GetStringLength() ? errors->GetStringPointer() : "failed";
        return false;
    }
    CComPtr<IDxcBlob> code;
    if (FAILED(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&code), nullptr)) || !code) {
        error = "no code";
        return false;
    }
    out.resize(code->GetBufferSize() / 4);
    std::char_traits<char>::copy(reinterpret_cast<char*>(out.data()), static_cast<const char*>(code->GetBufferPointer()),
                                 out.size() * 4);
    return true;
}

}  // namespace gpu
