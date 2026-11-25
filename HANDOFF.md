# Handoff notes (state as of 2026-11-25)

Start with **README.md** (what it is, setup, use, how it works, options). **PLAN.md** has the full
history and every measurement; **bench/RESULTS.md** has the iMac benchmarks.

## State
- **`main` has all the work** (protocol v7). Day to day:
  - the menu-bar app (`build/host/G4BridgeMenu.app`)
  - or `tools/run-screen.sh`
  - with `python3 tools/dashboard.py` for live charts
- **Confirmed by the user:**
  - text native 1x
  - the cache flush fixed the horizontal-row artifacts
  - video mode works well
  - drags are fine after the detection fix
  - the menu app's Start/Stop works
  - the pointer looks good
- **Recently changed, not yet judged by eye:** the display-gamma 1.8 correction (text should look closer
  to Leopard's own rendering).

## Working agreements with the user
- Ask before anything that captures or affects their real screen. Only the virtual display is captured,
  and frames are never written to disk outside explicit debug options.
- **Input capture is off** at their request: no `--inject`, no `--input`, no `SYNTH`/`inputsynth`.
- They often run their own bridge session. **Check for one before using the iMac.** Stop it for
  benchmarks (they asked for that) and tell them.
- Don't claim a visual artifact is fixed from logs or snapshots; ask them to look.
- Research prior art before building infrastructure, and report results honestly, failures included.
- Commit with the Co-Authored-By trailer. There's no git remote.

## Access
- `ssh imac` (192.168.2.3, direct cable, OpenSSH 5.2, RSA key). The iMac stays offline.
- Leopard has no `pkill`/`pgrep`: use `ps -axo pid,command | grep '[.]/client'`.

## Possible next steps
- Menu app: start at login.
- Cursor as an overlay: position and shape sent separately, drawn on top by the iMac.
- Dragging a *playing* video drops to an even 30 fps for those seconds (content changes as it moves, so
  it can't be copied).
- Full-screen video is capped at 480×300 for 60 fps or 720×450 at 30. 720×450 at 60 failed even with
  libjpeg-turbo: decode ~9–12 ms plus the GPU's texture fetch.
