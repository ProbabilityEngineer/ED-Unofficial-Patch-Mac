#pragma once

#include <cstddef>
#include <cstdint>

namespace edvr {
// Creation-time cache for the manually armed, exact-resource producer probe.
// Count and byte budgets are independent; arithmetic never wraps.
inline constexpr bool flatProbeShaderFits(size_t count, size_t used, size_t incoming) {
    constexpr size_t budget = 16u * 1024u * 1024u;
    return count < 2048 && incoming > 0 && incoming <= 1024u * 1024u &&
        used <= budget && incoming <= budget - used;
}
// Missing bytecodes in the verified Epic 37062878/frame36865 contract.
// This is capture admission only; it grants no motion or treatment support.
struct FlatShaderCaptureKey { char stage; uint64_t hash; };
inline constexpr FlatShaderCaptureKey kFlatShaderCaptureKeys[] = {
    {'v', 0x1F3AD1584D7FA3C8ull}, {'v', 0x4D516EF05C68FFA5ull},
    {'v', 0x06DFDD62A0DF8791ull}, {'v', 0x8BD7C37ABCEE7E45ull},
    {'v', 0x65A104DD004F56B8ull}, {'v', 0x8176C9726939E516ull},
    {'p', 0x147E748F4CD3AE9Aull}, {'p', 0x5E17E115A911BF3Aull},
    {'p', 0x17D38FAC3280DC85ull}, {'p', 0xEBA3FAA76D616AB6ull},
    {'p', 0xBA65C50BBA1ECCBBull}, {'p', 0x40E82D7E4A32D1FFull},
    {'p', 0xFEE777E92850B390ull},
    // 2026-10-03 flat on-foot camera conflicts: capture both exact shader
    // pairs before considering any change to HDR camera admission.
    {'v', 0xD82FF0374080640Dull}, {'p', 0x46F92DC71BF8DFA5ull},
    {'v', 0x479789D0AA4876DFull}, {'p', 0xA80A924286B9BEB2ull},
    // 2026-12-04, HDR in the maps: the System Map's own tone pass (census 2026-11-29 08:56:43, draw #164) and its copy to the
    // output (#165), and the Galaxy Map frames' tonemap PS of the 2026-10-10 census (flat_ui_layer_math.h): an HDR replacement
    // for each needs its bytecode. Kept local, like every dump.
    {'v', 0xCFA91824129ECBBCull}, {'p', 0x9270C355389DA302ull},
    {'v', 0x20F383BBAC05C031ull}, {'p', 0xDED8796049C7BB4Aull},
    {'p', 0xC89DD4ED362D743Full},
    // 2026-12-04, shop preview models without AA (Pioneer Supplies): the small blended draws of the 2026-11-24 census into the
    // 1024x1024 preview target.
    {'v', 0xAD5A48A68F9E6C6Eull}, {'p', 0xEFFF5BBE7F472CECull},
    // 2026-12-05: the shop preview's tone (census 2026-12-05 07:41:00, Pioneer Supplies with the suit up, draw #127: vs CFA91824129ECBBC,
    // the world's LUT, HDR scene and bloom at t0..t2). Neither the AA nor the HDR knows it, so the preview drew with no AA
    // (no-known-tone-pass the whole visit) and, very likely, in SDR. Teaching either needs its bytecode.
    {'p', 0x2427BEBC2082175Dull},
    // 2026-12-05, the shop preview's missing AA: every frame of the visit refused no-supported-motion-source-pair, vetoed by 2 draws of
    // the NPC eyes' family (vs DB14AF2F2F33D220) with its flat pixel shader 04E1EB5F97868490, which the family (keyed for VR's 7AA0441E,
    // live in flat with fix.character_motion) does not list. Keying it as the family's flat companion, as the hair's ED91, needs both stages.
    {'v', 0xDB14AF2F2F33D220ull}, {'p', 0x04E1EB5F97868490ull},
};
inline constexpr size_t kFlatShaderCaptureCount =
    sizeof(kFlatShaderCaptureKeys) / sizeof(kFlatShaderCaptureKeys[0]);
inline constexpr uint32_t flatShaderCaptureBit(bool flat, char stage, uint64_t hash) {
    if (flat) for (size_t i = 0; i < kFlatShaderCaptureCount; ++i)
        if (kFlatShaderCaptureKeys[i].stage == stage && kFlatShaderCaptureKeys[i].hash == hash)
            return uint32_t(1) << i;
    return 0;
}
static_assert(kFlatShaderCaptureCount == 27 && kFlatShaderCaptureCount <= 32,
              "bounded capture mask must cover the exact missing shader set");
} // namespace edvr
