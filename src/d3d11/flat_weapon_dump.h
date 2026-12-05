// TEMPORARY (weapon AA diagnostic round 4, 2026-12-05): one frame of the SDK foreground map's inputs and output, to files.
//
// Held first-person weapons are never anti-aliased: the map that gives their pixels motion is empty or names another draw at nearly every gun
// pixel (rounds 1-3, docs/todo.md on the todo branch). The press of the census key (F6) arms this; the next frame the map draws with any
// draw arms it. That frame the map's pixel shader writes, at every pixel a replayed triangle covers, no check made: x the slot it read, y the
// primitive, z its raster depth, w 5 (identityMode.w 3); the prep refuses those pixels for that frame (w 5 is no sample). Then the owner
// texture (the game's draws' marks: x -(slot*2+3), y raster depth, z primitive, w provenance), the raw depth, the map, and each draw's
// captured positions and particulars are copied to staging, read back with a wait (one frame's stall), and written to
// edup_logs\weapon_dump_<frame>\: owners.bin, rawdepth.bin, map.bin (tight rows, little-endian), draw_NNN_positions.bin (float4 clip
// positions, one per index, as the stream output wrote them), draw_NNN_prior0.bin (the first prior's, when there is one), and meta.txt.
// Nothing is read back or written on any other frame.
#pragma once

#include <d3d11.h>
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../common/log.h"   // Log::get().note

namespace edvr::weapon_dump {

inline std::atomic<uint32_t> g_request{0};
// TEMPORARY (weapon AA diagnostic round 6): the MetalFX copy-route step's images, the next MetalFX resolve after F6 (flat_mono_resolve.cpp).
inline std::atomic<uint32_t> g_mfxRequest{0};
inline std::wstring& dumpRoot() { static std::wstring* d = new std::wstring; return *d; }   // leaked: no destruction order at unload

// Set by the census key's handler (flat_runtime.cpp): the logs folder and the request.
inline void request(const std::wstring& logDir) {
    dumpRoot() = logDir;
    // Round 7: F6 asks for the MetalFX step alone, four frames in a row. The weapon map's dump (g_request) replaces that frame's map, so
    // every weapon pixel was refused in the MetalFX dump of the same frame (mfx_dump_10809); it is no longer asked.
    g_mfxRequest.store(4, std::memory_order_release);
    // Round 8: the weapon map's own data again, in the same frame, but with the map left in its ordinary mode (motion), so the frame stays
    // as every other (flat_foreground_motion.h no longer sets the slot-dump mode).
    g_request.store(1, std::memory_order_release);
}

inline uint32_t texelBytes(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_UINT: return 16;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS: return 8;
        case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return 8;
        case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_TYPELESS: return 8;
        case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT: return 4;
        case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_TYPELESS: return 4;
        case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_TYPELESS: return 1;
        default: return 0;
    }
}

inline bool writeFile(const std::wstring& path, const void* data, size_t bytes) {
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    const bool ok = std::fwrite(data, 1, bytes, f) == bytes;
    std::fclose(f);
    return ok;
}

// Copies a whole 2D texture (an SRV's or an RTV's resource) to staging and writes its tight rows. Returns the format, or UNKNOWN on failure.
inline DXGI_FORMAT dumpTexture(ID3D11DeviceContext* ctx, ID3D11Resource* resource, const std::wstring& path, uint32_t& w, uint32_t& h,
                               const char** why) {
    ID3D11Texture2D* tex = nullptr;
    if (!resource || FAILED(resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) || !tex) {
        *why = "not-a-2d-texture";
        return DXGI_FORMAT_UNKNOWN;
    }
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    w = d.Width; h = d.Height;
    const uint32_t bpt = texelBytes(d.Format);
    if (!bpt || d.SampleDesc.Count != 1) { tex->Release(); *why = "format-or-samples"; return DXGI_FORMAT_UNKNOWN; }
    D3D11_TEXTURE2D_DESC s = d;
    s.MipLevels = 1; s.ArraySize = 1; s.Usage = D3D11_USAGE_STAGING; s.BindFlags = 0; s.CPUAccessFlags = D3D11_CPU_ACCESS_READ; s.MiscFlags = 0;
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    ID3D11Texture2D* staging = nullptr;
    const HRESULT hr = dev ? dev->CreateTexture2D(&s, nullptr, &staging) : E_FAIL;
    if (dev) dev->Release();
    if (FAILED(hr) || !staging) { tex->Release(); *why = "staging-create"; return DXGI_FORMAT_UNKNOWN; }
    ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, tex, 0, nullptr);
    tex->Release();
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) { staging->Release(); *why = "map"; return DXGI_FORMAT_UNKNOWN; }
    std::vector<uint8_t> tight(size_t(w) * h * bpt);
    for (uint32_t y = 0; y < h; ++y)
        std::memcpy(tight.data() + size_t(y) * w * bpt, static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch, size_t(w) * bpt);
    ctx->Unmap(staging, 0);
    staging->Release();
    if (!writeFile(path, tight.data(), tight.size())) { *why = "write"; return DXGI_FORMAT_UNKNOWN; }
    return d.Format;
}

// Copies `bytes` from the start of a buffer view's range (its FirstElement, in the view's element size) and writes them. elementBytes is
// the view's element size (16 for the positions' float4, 4 for the retained R32_UINT index).
inline bool dumpBufferView(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* view, uint32_t elementBytes, uint32_t bytes,
                           const std::wstring& path, std::vector<uint8_t>* keep, const char** why) {
    if (!view) { *why = "no-view"; return false; }
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
    view->GetDesc(&vd);
    ID3D11Resource* res = nullptr;
    view->GetResource(&res);
    ID3D11Buffer* buf = nullptr;
    if (!res || FAILED(res->QueryInterface(__uuidof(ID3D11Buffer), reinterpret_cast<void**>(&buf))) || !buf) {
        if (res) res->Release();
        *why = "not-a-buffer";
        return false;
    }
    res->Release();
    D3D11_BUFFER_DESC bd{};
    buf->GetDesc(&bd);
    const uint32_t first = vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFER ? vd.Buffer.FirstElement * elementBytes : 0;
    if (first >= bd.ByteWidth) { buf->Release(); *why = "range"; return false; }
    if (bytes > bd.ByteWidth - first) bytes = bd.ByteWidth - first;
    D3D11_BUFFER_DESC sd{};
    sd.ByteWidth = bytes; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    ID3D11Buffer* staging = nullptr;
    const HRESULT hr = dev ? dev->CreateBuffer(&sd, nullptr, &staging) : E_FAIL;
    if (dev) dev->Release();
    if (FAILED(hr) || !staging) { buf->Release(); *why = "staging-create"; return false; }
    D3D11_BOX box{first, 0, 0, first + bytes, 1, 1};
    ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, buf, 0, &box);
    buf->Release();
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) { staging->Release(); *why = "map"; return false; }
    const bool ok = path.empty() || writeFile(path, m.pData, bytes);
    if (keep) keep->assign(static_cast<const uint8_t*>(m.pData), static_cast<const uint8_t*>(m.pData) + bytes);
    ctx->Unmap(staging, 0);
    staging->Release();
    if (!ok) *why = "write";
    return ok;
}

inline std::wstring folderFor(unsigned frame, const wchar_t* kind = L"weapon_dump") {
    wchar_t name[96];
    std::swprintf(name, 96, L"\\%ls_%u", kind, frame);
    std::wstring dir = dumpRoot() + name;
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

}  // namespace edvr::weapon_dump
