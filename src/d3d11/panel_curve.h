#pragma once

struct ID3D11DeviceContext;

namespace edvr {

// The game's real DrawIndexedInstanced, passed in rather than looked up so
// re-issued draws do not re-enter the draw thunks.
typedef void(__stdcall* PanelCurveDrawFn)(ID3D11DeviceContext*, unsigned int,
                                          unsigned int, unsigned int, int,
                                          unsigned int);

}  // namespace edvr
