// The callback relay: the machine code a CodeHook's E9 jumps to when the C++ replacement is out of its reach.
//
// This DLL loads more than two gigabytes from the game, so a five-byte E9 cannot reach a C++ replacement. CodeHook patches the
// target with an E9 to a relay placed within two gigabytes, and the relay does the rest. RAX, R11 and the flags are volatile and
// none of the hooked functions reads them on entry. (Moved from the VR avatar hooks' avatar_hooks_core.h when those were removed;
// skin_entity_hook.cpp is the one user.)
//
// THE CALLBACK RELAY (44 bytes): a gate in memory, a C++ callback, the trampoline.
//   mov rax,&gate; cmp qword ptr [rax],0; je original; jmp [callback]; original: jmp [trampoline]
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace edvr {
namespace relay {

constexpr size_t kCallbackRelayBytes = 44, kCallbackRelayTrampolineAt = 36, kCallbackRelayGateAt = 2, kCallbackRelayCallbackAt = 22;
inline void buildCallbackRelay(uint8_t* code, const void* gate, const void* callback) {
    const uint8_t body[kCallbackRelayBytes] = {
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,                     //  0: mov rax, imm64 (&gate)
        0x48, 0x83, 0x38, 0x00,                                 // 10: cmp qword ptr [rax], 0
        0x74, 0x0E,                                             // 14: je original (30)
        0xFF, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,        // 16: jmp qword ptr [rip+0]; dq callback   [at 22]
        0xFF, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};       // 30: original: jmp qword ptr [rip+0]; dq trampoline [at 36]
    std::memcpy(code, body, sizeof(body));
    const uintptr_t g = reinterpret_cast<uintptr_t>(gate), c = reinterpret_cast<uintptr_t>(callback);
    std::memcpy(code + kCallbackRelayGateAt, &g, 8);
    std::memcpy(code + kCallbackRelayCallbackAt, &c, 8);
}

}  // namespace relay
}  // namespace edvr
