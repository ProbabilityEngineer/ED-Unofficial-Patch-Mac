#pragma once
#include "../../src/d3d11/hdr_output_shaders.h"
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace hdr_shader_tests {
using Microsoft::WRL::ComPtr;

inline ComPtr<ID3DBlob> compile(const char* source, const char* entry, const char* profile,
                               const D3D_SHADER_MACRO* macros = nullptr) {
    ComPtr<ID3DBlob> code, errors;
    const HRESULT hr = D3DCompile(source, std::strlen(source), "HDR regression", macros, nullptr,
                                 entry, profile, 0, 0, &code, &errors);
    if (FAILED(hr)) {
        if (errors) std::printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
        code.Reset();
    }
    return code;
}

// The game's map tone, ps 9270C355389DA302, transcribed from its disassembly (the bytecode stays local): one channel's display value
// and the pass's alpha, for the constants below.
struct MapConstants { float cb[11][4]; };
inline float mapGameChannel(const MapConstants& k, float sceneR, float sceneG, float sceneB, int channel, float* alpha, float sceneA) {
    const float E = k.cb[2][0], cap = 64500.0f * E;
    const float sIn[3] = {sceneR, sceneG, sceneB};
    float h[3];
    for (int c = 0; c < 3; ++c) {
        const float s = sIn[c] * E;
        const float b = std::fmin(std::fmax(sIn[c] * 0.05f * E, 0.0f), cap);   // the test's bloom is 5% of the scene
        float x = k.cb[1][3] >= 0.0f ? s + k.cb[1][3] * (b - s) : s + b;
        x = std::fmin(std::fmax(x, 0.0f), cap) * k.cb[7][0];
        const float A = k.cb[3][0], B = k.cb[3][1], C = k.cb[3][2], D = k.cb[3][3], Ee = k.cb[4][0], F = k.cb[4][1];
        float v = ((x * (A * x + C * B) + D * Ee) / (x * (A * x + B) + D * F) - Ee / F) / k.cb[4][2];
        v = std::exp2(std::log2(v) * k.cb[9][2]);
        h[c] = std::fmin(std::fmax(v * k.cb[10][1] + k.cb[9][1], 0.0f), 1.0f);
    }
    const float l = h[0] * 0.3086f + h[1] * 0.6094f + h[2] * 0.082f;
    *alpha = std::fmin(std::fmax(sceneA * E, 0.0f), cap);
    const float g = (k.cb[10][2] * (h[channel] - l) + l) * k.cb[10][0];
    return std::fmin(std::fmax(g, 0.0f), 64500.0f);
}

template<class Check> void mapTone(Check check, ID3D11Device* device, ID3D11DeviceContext* context) {
    // 256 grey levels from 2^-10 to 2^10.4, then the same levels in an orange (1, 0.5, 0.25); bloom 5% of the scene.
    std::string source = edvr::kHdrMapToneReplacementPs;
    source += "\nRWStructuredBuffer<float4> result : register(u0);\n"
              "[numthreads(64,1,1)] void mapTest(uint3 id:SV_DispatchThreadID) {\n"
              "  const uint i = id.x & 255; const float v = exp2(i * 0.08 - 10.0);\n"
              "  const float3 c = id.x < 256 ? v.xxx : v * float3(1.0, 0.5, 0.25);\n"
              "  result[id.x] = mapTone(float4(c, 0.5), c * 0.05); }\n";
    const D3D_SHADER_MACRO macros[] = {{"PEAK_WHITE_NITS", "1000.0"}, {"DIFFUSE_WHITE_NITS", "200.0"}, {nullptr, nullptr}};
  for (int vivid = 0; vivid < 2; ++vivid) {
    // Auto: the release at 60% of white; Vivid: at mid grey (the picture is the game's own below about 0.79 and 0.44 encoded).
    const D3D_SHADER_MACRO vividMacros[] = {{"PEAK_WHITE_NITS", "1000.0"}, {"DIFFUSE_WHITE_NITS", "200.0"},
                                            {"MAP_RELEASE_Y", "MAP_RELEASE_MIDGREY"}, {nullptr, nullptr}};
    const float below = vivid ? 0.4f : 0.7f;
    auto code = compile(source.c_str(), "mapTest", "cs_5_0", vivid ? vividMacros : macros);
    check(code != nullptr, "map tone function compiles for execution");
    if (!code) return;
    ComPtr<ID3D11ComputeShader> shader;
    if (FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader))) {
        check(false, "map tone compute shader"); return;
    }
    constexpr unsigned kCount = 512;
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = 256; desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> constants, output, staging;
    if (FAILED(device->CreateBuffer(&desc, nullptr, &constants))) { check(false, "map constants"); return; }
    desc.ByteWidth = kCount * 16; desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; desc.StructureByteStride = 16;
    if (FAILED(device->CreateBuffer(&desc, nullptr, &output))) { check(false, "map output"); return; }
    desc.BindFlags = 0; desc.MiscFlags = 0; desc.StructureByteStride = 0;
    desc.Usage = D3D11_USAGE_STAGING; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateBuffer(&desc, nullptr, &staging))) { check(false, "map readback"); return; }
    D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
    view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; view.Buffer.NumElements = kCount;
    ComPtr<ID3D11UnorderedAccessView> uav;
    if (FAILED(device->CreateUnorderedAccessView(output.Get(), &view, &uav))) { check(false, "map UAV"); return; }
    // Hable's published constants (A..F 0.15 0.5 0.1 0.2 0.02 0.3, white 11.2) as a stand-in for the game's; two gradings: the
    // identity, and the game's knobs moved (gamma 1/2.2 throughout, contrast 1.05, lift -0.01, saturation 1.1).
    for (int grading = 0; grading < 2; ++grading) {
        MapConstants k{};
        const float A = 0.15f, B = 0.5f, C = 0.1f, D = 0.2f, Ee = 0.02f, F = 0.3f, W = 11.2f;
        const float curveW = ((W * (A * W + C * B) + D * Ee) / (W * (A * W + B) + D * F)) - Ee / F;
        k.cb[1][3] = 0.1f; k.cb[2][0] = 1.0f;
        k.cb[3][0] = A; k.cb[3][1] = B; k.cb[3][2] = C; k.cb[3][3] = D;
        k.cb[4][0] = Ee; k.cb[4][1] = F; k.cb[4][2] = curveW;
        k.cb[7][0] = 2.0f;
        k.cb[9][1] = grading ? -0.01f : 0.0f; k.cb[9][2] = 1.0f / 2.2f;
        k.cb[10][0] = 1.0f; k.cb[10][1] = grading ? 1.05f : 1.0f; k.cb[10][2] = grading ? 1.1f : 1.0f;
        context->UpdateSubresource(constants.Get(), 0, nullptr, &k, 0, 0);
        context->CSSetShader(shader.Get(), nullptr, 0);
        ID3D11Buffer* b = constants.Get(); context->CSSetConstantBuffers(2, 1, &b);
        ID3D11UnorderedAccessView* u = uav.Get(); context->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
        context->Dispatch(kCount / 64, 1, 1);
        u = nullptr; context->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
        context->CopyResource(staging.Get(), output.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) { check(false, "map readback completes"); return; }
        float out[kCount][4];
        std::memcpy(out, mapped.pData, sizeof out);
        context->Unmap(staging.Get(), 0);

        const float peakEncoded = std::pow(1000.0f / 200.0f, 1.0f / 2.2f);
        bool finite = true, belowSame = true, rising = true, underPeak = true, alphaSame = true;
        unsigned compared = 0;
        float prev = -1.0f, top = 0.0f, worst = 0.0f;
        for (unsigned i = 0; i < kCount; ++i) {
            const float v = std::exp2((i & 255) * 0.08f - 10.0f);
            const float r = v, gg = i < 256 ? v : v * 0.5f, bb = i < 256 ? v : v * 0.25f;
            for (int c = 0; c < 4; ++c) finite = finite && std::isfinite(out[i][c]);
            float alpha = 0.0f;
            const float game[3] = {mapGameChannel(k, r, gg, bb, 0, &alpha, 0.5f),
                                   mapGameChannel(k, r, gg, bb, 1, &alpha, 0.5f),
                                   mapGameChannel(k, r, gg, bb, 2, &alpha, 0.5f)};
            alphaSame = alphaSame && std::abs(out[i][3] - alpha) < 1e-6f;
            // Below the release (60% of white, about 0.79 encoded; 0.82 with the contrast) the picture is the game's own.
            if (std::fmax(game[0], std::fmax(game[1], game[2])) < below) {
                for (int c = 0; c < 3; ++c) {
                    const float err = std::abs(out[i][c] - game[c]);
                    worst = std::fmax(worst, err);
                    belowSame = belowSame && err < 2e-4f;
                }
                ++compared;
            }
            const float m = std::fmax(out[i][0], std::fmax(out[i][1], out[i][2]));
            if (i < 256) {
                rising = rising && m >= prev - 1e-5f;
                prev = m;
                top = std::fmax(top, m);
            }
            underPeak = underPeak && m <= peakEncoded + 1e-4f;
        }
        if (!belowSame) std::printf("  map tone: worst difference below the release %.6f\n", worst);
        check(finite, "map tone is finite from black to 64500");
        check(compared > (vivid ? 60u : 150u) && belowSame, "map tone below the release is the game's own picture");
        check(rising, "map tone rises with the scene's light");
        check(underPeak, "map tone never passes the display's peak");
        check(top > 1.3f, "map tone carries highlights above SDR white");
        check(alphaSame, "map tone keeps the game's alpha");
    }
  }
}

template<class Check> void run(Check check, bool hardware) {
    for (bool noBloom : {false, true}) {
        const D3D_SHADER_MACRO macros[] = {{"HDR_TONE_NO_BLOOM", "1"}, {nullptr, nullptr}};
        auto code = compile(edvr::kHdrToneReplacementPs, "m", "ps_5_0", noBloom ? macros : nullptr);
        check(code != nullptr, "production HDR tone variant compiles");
        if (!code) continue;
        ComPtr<ID3D11ShaderReflection> reflection;
        const HRESULT hr = D3DReflect(code->GetBufferPointer(), code->GetBufferSize(),
                                       IID_ID3D11ShaderReflection, &reflection);
        check(SUCCEEDED(hr), "tone bytecode reflects");
        if (!reflection) continue;
        D3D11_SHADER_INPUT_BIND_DESC desc{};
        check(SUCCEEDED(reflection->GetResourceBindingDescByName("t1", &desc)) && desc.BindPoint == 1,
              "tone variant reads scene t1");
        check(SUCCEEDED(reflection->GetResourceBindingDescByName("s1", &desc)) && desc.BindPoint == 1,
              "tone variant reads sampler s1");
        check(SUCCEEDED(reflection->GetResourceBindingDescByName("cb2", &desc)) && desc.BindPoint == 2,
              "tone variant reads engine b2");
        check(SUCCEEDED(reflection->GetResourceBindingDescByName("t0", &desc)) && desc.BindPoint == 0 &&
                  desc.Dimension == D3D_SRV_DIMENSION_TEXTURE3D,
              "tone variant reads the game's colour LUT as a 3D texture at t0, as the original does");
        check(SUCCEEDED(reflection->GetResourceBindingDescByName("s0", &desc)) && desc.BindPoint == 0,
              "tone variant samples the LUT with the game's s0");
        const bool texture = SUCCEEDED(reflection->GetResourceBindingDescByName("t2", &desc));
        const bool sampler = SUCCEEDED(reflection->GetResourceBindingDescByName("s2", &desc));
        check(texture == !noBloom && sampler == !noBloom,
              "only the bloom variant reads t2/s2; no-bloom never reads absent bloom bindings");
    }
    auto copy = compile(edvr::kHdrCopyScalePs, "m", "ps_5_0");
    check(copy != nullptr, "production copy conversion compiles");

    // The shop preview's tone: the world's slots (t0 3D LUT, t1 scene, t2 bloom), live nits, fixed exposure.
    {
        const D3D_SHADER_MACRO shop[] = {{"EDVR_LIVE_NITS", "1"}, {"HDR_TONE_FIXED_EXPOSURE", "1"}, {nullptr, nullptr}};
        auto code = compile(edvr::kHdrToneReplacementPs, "m", "ps_5_0", shop);
        check(code != nullptr, "shop preview tone variant compiles");
        ComPtr<ID3D11ShaderReflection> reflection;
        if (code) D3DReflect(code->GetBufferPointer(), code->GetBufferSize(), IID_ID3D11ShaderReflection, &reflection);
        D3D11_SHADER_INPUT_BIND_DESC desc{};
        check(reflection && SUCCEEDED(reflection->GetResourceBindingDescByName("t0", &desc)) && desc.BindPoint == 0 &&
                  desc.Dimension == D3D_SRV_DIMENSION_TEXTURE3D &&
                  SUCCEEDED(reflection->GetResourceBindingDescByName("t1", &desc)) && desc.BindPoint == 1 &&
                  SUCCEEDED(reflection->GetResourceBindingDescByName("t2", &desc)) && desc.BindPoint == 2,
              "shop preview tone reads the LUT, scene and bloom where the game's does");
        D3D11_SIGNATURE_PARAMETER_DESC in{};
        check(reflection && SUCCEEDED(reflection->GetInputParameterDesc(0, &in)) && in.SemanticIndex == 1 && in.Mask == 0x3,
              "shop preview tone takes TEXCOORD1.xy only, as the game's does");
    }

    // The maps' tone: the game's t0 scene and t1 bloom, both 2D, and nothing else.
    {
        auto map = compile(edvr::kHdrMapToneReplacementPs, "m", "ps_5_0");
        check(map != nullptr, "map tone replacement compiles");
        ComPtr<ID3D11ShaderReflection> reflection;
        if (map) D3DReflect(map->GetBufferPointer(), map->GetBufferSize(), IID_ID3D11ShaderReflection, &reflection);
        D3D11_SHADER_INPUT_BIND_DESC desc{};
        check(reflection && SUCCEEDED(reflection->GetResourceBindingDescByName("t0", &desc)) && desc.BindPoint == 0 &&
                  desc.Dimension == D3D_SRV_DIMENSION_TEXTURE2D,
              "map tone reads the scene as a 2D texture at t0, as the game's does");
        check(reflection && SUCCEEDED(reflection->GetResourceBindingDescByName("t1", &desc)) && desc.BindPoint == 1,
              "map tone reads the bloom at t1");
        check(reflection && FAILED(reflection->GetResourceBindingDescByName("t2", &desc)),
              "map tone reads nothing the game's shader does not bind");
    }

    // Execute the production exposure function, not a second HLSL copy of it.
    // The reference below follows the captured no-bloom DXBC operations.
    std::string source = edvr::kHdrToneReplacementPs;
    source += "\nRWStructuredBuffer<float> result : register(u0);\n"
              "[numthreads(1,1,1)] void exposureTest(uint3 id:SV_DispatchThreadID)"
              "{ result[0] = autoExposure(1.0); }\n";
    auto code = compile(source.c_str(), "exposureTest", "cs_5_0");
    check(code != nullptr, "production exposure function compiles for execution");
    if (!code) return;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const HRESULT hr = D3D11CreateDevice(nullptr, hardware ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP,
        nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
    check(SUCCEEDED(hr), "exposure regression device");
    if (!device) return;
    ComPtr<ID3D11ComputeShader> shader;
    if (FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader))) {
        check(false, "exposure compute shader"); return;
    }
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = 256; desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> constants, output, staging;
    if (FAILED(device->CreateBuffer(&desc, nullptr, &constants))) { check(false, "exposure constants"); return; }
    desc.ByteWidth = 4; desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; desc.StructureByteStride = 4;
    if (FAILED(device->CreateBuffer(&desc, nullptr, &output))) { check(false, "exposure output"); return; }
    desc.BindFlags = 0; desc.MiscFlags = 0; desc.StructureByteStride = 0;
    desc.Usage = D3D11_USAGE_STAGING; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateBuffer(&desc, nullptr, &staging))) { check(false, "exposure readback"); return; }
    D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
    view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; view.Buffer.NumElements = 1;
    ComPtr<ID3D11UnorderedAccessView> uav;
    if (FAILED(device->CreateUnorderedAccessView(output.Get(), &view, &uav))) { check(false, "exposure UAV"); return; }
    for (bool boosted : {false, true}) {
        float cb[16][4]{};
        cb[7][1] = 0.25f; cb[7][2] = 2.0f; cb[7][3] = 1.0f;
        cb[8][0] = 0.7f; cb[8][1] = 1.0f; cb[8][2] = boosted ? 1.0f : 0.0f;
        context->UpdateSubresource(constants.Get(), 0, nullptr, cb, 0, 0);
        context->CSSetShader(shader.Get(), nullptr, 0);
        ID3D11Buffer* b = constants.Get(); context->CSSetConstantBuffers(2, 1, &b);
        ID3D11UnorderedAccessView* u = uav.Get(); context->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
        context->Dispatch(1, 1, 1);
        u = nullptr; context->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
        context->CopyResource(staging.Get(), output.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT read = context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        check(SUCCEEDED(read), "exposure readback completes");
        if (FAILED(read)) continue;
        const float actual = *static_cast<const float*>(mapped.pData);
        context->Unmap(staging.Get(), 0);
        const double bias = 0.7 + (boosted ? 1.4 : 0.0);
        const double divisor = std::log2(1.0 + std::exp2(-bias)) * 0.30103 + 2.0;
        const double expected = (2.0 * 1.03 - 2.0 / divisor) * std::exp2(-0.25);
        check(std::isfinite(actual) && std::abs(actual - expected) < 1e-5,
              "exposure subtracts bias, matching captured engine DXBC");
    }
    mapTone(check, device.Get(), context.Get());
}
} // namespace hdr_shader_tests
