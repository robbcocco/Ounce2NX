# Runtime

Everything from the title's start to the game's stop.

| File | Responsibility |
|---|---|
| `boot.c` | Boot sequence, cleanup on failure, supervisor loop, final report |
| `selftest.c` | Self-test of the rewrite, map and gate path on synthetic code |
| `rewrite.c` | Cortex-A57 rewriter: in-place rewrites and per-site stubs |
| `layout.c` | Arena layout: modules in load order, each followed by its rewrite stubs, then the patch area |
| `loader.c` | Own process handle, heap sizing, permissions, unmapping |
| `gate.c`, `gate_asm.s` | SVC gate: trampoline, dispatcher, real-SVC table, game entry |
| `ipc.c`, `iface.c` | Service trace, Switch 2 command handling, local objects and their tables |
| `s2only.c` | Hooks for Switch 2-only SDK features (no guest, no sensor) |
| `crash.c` | CPU exception handler for every thread |
| `logfile.c` | Drains the log ring to the SD card |
| `stall.c` | Stall report: thread registers and call chains when the game stops presenting |
| `gamelog.c` | The game's debug print and probes |
| `commit_boot.c`, `commit_asm.s` | Lazy memory: setup, self-test, the fault entry |
| `reclaim.c` | Gives all-zero lazy memory back when the process runs short |
| `zerofill.c` | Zero fills of lazy memory |
| `romfs_boot.c`, `romfs_io.c` | RomFS from the SD card: image build at boot, reads on game threads |
| `hook.c`, `hook_asm.s` | Function hooks by exported symbol, veneers |
| `gfx.c`, `gfx_service.c` | Graphics hooks (nv, vi) and the graphics service thread |
| `nvn.c` | NVN entry points on game threads: objects, command buffer recording |
| `nvn_dk.c` | NVN service thread on deko3d: memory, textures, shaders, submits, presents |
| `nvn_vpool.c` | NVN virtual memory pools: GPU ranges, page mappings, textures in them |
| `nvn_selftest.c`, `nvn_cstest.c` | NVN self-test and console compute shader tests |
| `saltynx.c` | Frame rate and resolutions for SaltyNX overlays: finds the NX-FPS block, updates it at each present |
| `movie.c`, `movie_vpx.c` | The SDK's movie decoder, taken over: methods and the libvpx worker |
| `shaders/` | The runtime's own test shaders (compiled with uam at build time) |

Rules:

- Code that runs on game threads (see `GAME_THREAD_OBJS` and the NVN and movie
  notes in `app/Makefile`) uses no newlib or libnx thread state and no
  blocking locks.
- Every unimplemented operation returns a typed error and logs once.
- No title IDs, fixed addresses or per-game values in this directory.
