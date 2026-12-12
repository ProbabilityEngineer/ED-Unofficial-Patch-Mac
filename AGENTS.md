# ED Unofficial Patch for Mac — working rules

This is the repository's agent instruction file (`CLAUDE.md` imports it for
Claude Code; do not duplicate instructions there). It is written for coding
agents working with the owner, a single developer, on a Mac.

ED Unofficial Patch for Mac is a flat-only macOS/CrossOver port of
[ED Unofficial Patch](https://github.com/characterecho-sean/ed-unofficial-patch)
(ED-UP, formerly EDVR) for Elite Dangerous: Odyssey. It is one `d3d11.dll`
proxy running inside a CrossOver bottle on DXMT (Direct3D 11 over Metal). The
VR runtime, on-foot VR, installer, launcher, DLSS and XeSS were stripped
(strip stages 1-2c). Test flights cost the owner real time: distinguish local
checks from game results.

## Context pointers

Read the matching guide before acting on its area:

| Area | Read |
|---|---|
| First time in the codebase | [docs/introduction.md](docs/introduction.md) — frame path, VR-era names, DXMT fork contract |
| Every diff or review | [CODING_STANDARDS.md](CODING_STANDARDS.md) — review bar (proven claims, one owner, shared state, every route, game addresses) |
| Game-build retargeting, draws, cameras | [GLOSSARY.md](GLOSSARY.md) — canonical domain terms |
| macOS / CrossOver build & DXMT | [docs/building.md](docs/building.md) — local toolchain, shims, DXMT builds |
| Upstream PRs (when asked) | [CONTRIBUTING.md](CONTRIBUTING.md) — `<type>/<area>/<slug>` branch names, one-fix-per-PR scope, validation reporting |

## Repositories and where things may go

| Repository | Pushes | Never |
|---|---|---|
| `ProbabilityEngineer/ED-Unofficial-Patch-Mac` (this one, formerly `ed-metalfx`; local `~/git/ports/ED-UP-Mac`) | `origin`, when asked | — |
| `characterecho-sean/ed-unofficial-patch` (formerly `edvr-unofficial-patch`) | an issue or a PR (via the owner's fork, targeting `development`, one fix per PR, `<type>/<area>/<slug>`, draft first; show text/diff first), **only when the owner asks** | push directly, or open a PR, comment or issue the owner did not ask for, by any route (URL, alias, API). Keep no permanent `upstream` push remote; read-only refs under `refs/up/` are local. |
| `ProbabilityEngineer/dxmt` (`~/git/forks/dxmt`) | `origin`, when asked | `3Shain/dxmt`: no push, PR, issue or comment (no-AI policy). Its `upstream` push URL is `/dev/null`. |

- **Other people's code stays local** unless the owner says otherwise, even on
  the owner's own forks. Plokhi's HDR and MetalFX work (`pr/82`) is published
  with their blessing. `private/metalfx4-friend-snapshot` (DXMT) stays local.
- **Third-party mods** (e.g. the EDUP-NHOE rumble mod) are read only: never
  pushed, patched or reported on the owner's behalf.
- **Never published:** game executables or bytecode beyond the test fixtures
  upstream already ships, Ghidra projects, decompiled material, `analysis/`
  (a separate private repository with its own `AGENTS.md`). Entire is enabled
  with uploads disabled; do not change that.

## Ask first

Each approval covers only the operation it names. Local commits on a work
branch (not `main`, not `todo`) and local builds need no permission: commit
and build as the work requires, and say what was committed and built. Ask
before:

- merging, pushing, tagging for publication, releases, and any commit on
  `main`;
- remote CI or anything metered (the owner builds locally; no CI unless asked);
- installing a DLL into a bottle or into CrossOver, or changing live settings;
- destructive operations, including deleting branches, killing processes and
  overwriting files you have not looked at;
- removing or renaming a config key or value: quote its name and current
  behaviour; once approved, list it in the commit message.

Scope: relevant inspection, edits, focused tests, local builds and self-tests
are included once work is approved. Report adjacent problems instead of
silently fixing them; no unrelated refactoring.

## Review, scope and context discipline

- **Apply [CODING_STANDARDS.md](CODING_STANDARDS.md) to every changed file**
  and use [GLOSSARY.md](GLOSSARY.md) terms. Validation reports name every check
  run, the commit SHA, and every skipped check with its reason.
- **Keep context tight.** Grep for the key or symbol first, then read bounded
  line ranges instead of whole large files (`flat_runtime.cpp`,
  `engine_velocity.cpp`, `edup.ini`, long docs). Read a `docs/` investigation's
  `## Status` block before its journal.
- **Agent material stays strippable.** `AGENTS.md`, `CLAUDE.md`, and `.agents/`
  are `export-ignore` in `.gitattributes` (checked by
  `tools/check_agent_material.py`, which also rejects hidden Unicode
  characters). Keep `docs/`, source comments, commit messages, shipped docs
  (`README.md`, `CONTRIBUTING.md`, `CODING_STANDARDS.md`), and release notes
  free of agent-addressed text.

## The owner's priorities

- **No graphical risk for small performance gains.** A fix that might show an
  artefact needs a clear reason.
- **Colour managed as correctly as possible.** The current star light colour
  (game-based tint) is the chosen one; a physical tint was tried and rejected.
- Plain, direct explanations. Say what was verified, what is a hypothesis, and
  what a flight would show.

## Machine, bottles and logs

- **Arm bottle:** `Elite-Arm` in CrossOver Preview (`/Applications/CrossOver Preview.app`),
  the main test rig. **Intel bottle:** `Elite`. Bottles live in
  `~/Library/Application Support/CrossOver/Bottles/`.
- **Game folder:** `drive_c/Program Files (x86)/Frontier/EDLaunch/Products/elite-dangerous-odyssey-64`.
  Logs: `edup_logs/edvr_gfx_*.log` there (`edvr_logs/` from builds before the
  ED-UP rename, 2026-12-02). The first line names the build
  (`git describe`) and link time: establish which build produced a log before
  attributing behaviour to it. `tools/edup_log.py` reads them.
- **DXMT in use:** CrossOver Preview `Contents/SharedSupport/CrossOver/lib/dxmt`.
  Stock is kept as `lib/dxmt-orig`; other builds sit beside it. The log says
  `discard workaround off` when the DXMT reports the write-mask fix.
- **Is Elite running?** `pgrep -f EliteDangerous >/dev/null; echo $?`. Never
  print `pgrep -fl` output or the game's command line: it carries auth tokens.
  Installs need only Elite closed; the launcher may stay open.
- Live `edup-flat.ini` (CRLF; `edvr-flat.ini` until the owner renames it, and
  the DLL reads that legacy name while no `edup-flat.ini` exists) is the
  owner's state: read it freely, change it
  only when asked, key by key, and show the diff.

## Building

- Local graphics DLL: `python3 tools/linux_toolchain.py build-graphics` (MSVC
  under CrossOver; cold about 2 min, warm about 30 s). Builds are kept in
  `build/graphics-builds/<time>-<branch>-<describe>/`. Redirect the output to
  a file in the scratchpad; never pipe a Wine build through `tail`.
- One build per change, from a commit: commit first, then build. If the
  build fails, fix it and amend that (local, unpushed) commit, then build
  again. The version (`git describe`) is baked in at compile time, so a
  build from uncommitted code is named `-dirty` and must not be flown; do
  not build dirty to check compilation and then build again clean.
- `build.bat` (full build, GPU tests, receipts) needs Windows and is not part
  of routine work; say when a C++ test could not be run here. Pure-CPU C++
  test rigs can be built and run locally under Wine with
  `python3 tools/linux_toolchain.py run-rig <rig>`. Never bypass or forge
  build gates or receipts.
- Runtime HLSL: Elite build 337337 removed `d3dcompiler_47.dll`, so CrossOver
  compiles runtime HLSL through Wine's `vkd3d-shader`. Validate shader edits
  with `fxc.exe` under both `WINEDLLOVERRIDES=d3dcompiler_47=n` and
  `d3dcompiler_47=b`.
- DXMT: build in `~/git/forks/dxmt` (`build/<name>-x64` with `toolchains/wine`,
  `build/<name>-arm64ec` with the Wine build installed in `~/Library/Developer/Toolchains/wine-prefix`).
- Run a tool's own `--self-test` when changing it. Every file-writing tool in
  `tools/` takes `--dry-run` (writes nothing on it), and every CLI carries
  `--self-test`. `edup_log.py --self-test` skips, by name, pins on sources the
  flat-only port removed.
- Line endings: `build.bat` is CRLF (edit byte-safely), the repo `edup.ini` is
  LF.

## Git

- Branch per piece of work; merge to `main` with `--no-ff` when approved.
- Check `git status -sb` before committing or merging; use a `git worktree` if
  another agent is active in the same checkout.
- Never a bare `git stash`/`pop` (the stack is shared across worktrees).
- Commits end with the active agent's `Co-Authored-By` trailer, as the
  session's attribution says.
- **Versions:** builds are named by `git describe --exclude 'feature/*'`. The
  base tag is `v0.22.3-mfx` (upstream 0.22.0 plus its 0.22.1-0.22.3 fixes);
  releases are `macos-vX.Y.Z`, starting at `macos-v0.23.0`.
- **Tags:** `feature/<name>` marks the commit where a feature became complete
  (add one when a feature lands); `archive/<name>` keeps an unmerged branch
  after the branch is deleted.
- **The to-do list** is `docs/todo.md` on the local branch `todo`, checked out
  at `~/git/ports/ed-metalfx-todo`. Keep it current when the backlog changes and
  commit it there. Never merge it into `main` and never push it: it is private
  working notes.

## Releases

A release is two zips on the GitHub release `macos-vX.Y.Z`:

1. `d3d11.dll`, `release/mac/edup-flat.ini` (the defaults), the licence
   notices (`LICENSE`, `FIDELITYFX-SDK-DX11-LICENSE.txt`,
   `DXBC-HASH-LICENSE.txt`, `MINIZ-LICENSE.txt`, and `SMAA-LICENSE.txt` from
   `src/d3d11/smaa/LICENSE.txt`: the map anti-aliasing compiles SMAA in;
   upstream's packaging and releases up to v0.23.4 left it out);
2. `dxmt-<version>.zip`: the DXMT build's `aarch64-*` and `x86_64-*` folders,
   with DXMT's licence and the source commit. Package the stripped files
   that `meson install` writes (`build/<name>-install-<arch>`, `strip = true`),
   never the unstripped ones in the build folder (v0.23.0 shipped those, about
   1 MB more per DLL). Leave out `d3d12.dll` and the `*.dll.a` import
   libraries.

Build both from clean commits (no `-dirty`). Installation is manual (README)
until an installer exists. The repository is private until the owner decides
to make it public.

## Runtime diagnosis

- Distinguish "never ran", "refused", "accepted" and "correct output".
- Prefer root causes over cosmetic compensation; record important ruled-out
  hypotheses briefly in the relevant doc.
- Do not ask for a flight when an existing log answers the question. When a
  flight is needed, say exactly what to do and what the log or the screen
  will show either way.
- Preserve hook displacement checks, protection transitions and recovery
  paths. Under Wine and FEX, address space near the game image is scarce:
  `src/common/code_hook.cpp` reserves near regions at DLL load.

## Layout

- `src/d3d11/`: graphics hooks and fixes; `src/common/`: shared code.
- `tools/`: build, log and test tooling; `tools/macos_wine/`: CrossOver shims.
- `docs/`: human-facing docs (many are upstream's VR-era design notes);
  `docs/building.md` has the macOS build. `.agents/`: agent-only handoffs
  (export-ignored).
- `edup.ini`: every setting, documented; `release/mac/`: release files.
- `CODING_STANDARDS.md`: code-review and correctness rules.
