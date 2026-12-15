# Retrom azahar Web port

`retrom-fork.json` owns the upstream baseline, maintenance branch, adapter ABI and
closed release asset set. The upstream checkout and RetroArch frontend are pinned;
`.github/retrom/prepare.py` verifies the frontend commit before compiling.

The native content receipt stays pending until the deferred `System::Load` finishes.
Encrypted content returns -2, other rejected content -1, and accepted content 1.
The host must not treat the EmulatorJS startup event as content acceptance.
The owned state receipt is reset by `retrom_state_load_begin` and completed only by
`retro_unserialize`; `retrom_state_load_result` returns 0, 1 or -1. The adapter waits
for this result before entering RUNNING. `retrom_async_ops_pending` returns 1 while
the 3DS kernel has pending `RunAsync` operations (matching `DrainAsyncOperations()`)
and 0 when quiescent, allowing the runtime host to drain pending async kernel work
before pausing for state save/restore; on Emscripten, `retro_unserialize` also
yields via `emscripten_sleep(1)` inside `DrainAsyncOperations()` if a new async
operation is still in flight so pthread Range reads waiting on main-thread
`retromContentRead` messages can complete instead of deadlocking. Container builds
pass the actual source revision explicitly so saved states never carry an unknown
build revision.

On-demand range reads use a hybrid main-thread Asyncify + pthread `Atomics.wait`
bridge: the linker sets `-s ASYNCIFY_STACK_SIZE=65536` and instruments both
`wasi_snapshot_preview1.fd_read` and `wasi_snapshot_preview1.fd_pread`, while
`-s ASYNCIFY_REMOVE` strips Asyncify overhead from pure hot non-I/O emulation
loops (ARM11 DynCom interpreter/translator, addressing modes, VFP,
`Memory::MemorySystem`, `Pica`, `AudioCore`/`Teakra`, and logging/fmt) while
preserving full Asyncify coverage across `Core::Timing`, `VideoCore`/`OpenGL`
(`SwapBuffers` / `video_frame_delay`), `Kernel`/`Service`, `retro_load_game`,
`Loader::*`, `FileSys::*`, `Z3DS`, and `retro_unserialize`
(`boost::serialization`). On Emscripten, `LibRetro::SubmitAudio()` buffers
emitted audio frames during `System::RunLoop()` and `LibRetro::FlushAudio()`
submits `audio_batch_cb` at the top level of `retro_run()` after `RunLoop()`
returns, so synchronous OpenAL `al_get_buffer()` → `retro_sleep(1)` never
unwinds Asyncify through excluded `AudioCore`/`Teakra` frames; `SoftwareKeyboard`
also defers `frontend_applet->Execute()` to `Update()` so `EmulatorJSShowKeyboard`
runs on the `Core::Timing` applet event outside `InterpreterMainLoop`. Under
`__EMSCRIPTEN__`, `DirectRomFSReader::CacheReady()` returns `false` and
`DirectRomFSReader::ReadFile()` synchronizes `cache` access with `cache_mutex`
(releasing the lock around `ReadAtBytes`) so gameplay RomFS reads always run on
`RunAsync` pthreads without triggering main-thread Asyncify suspends. Emscripten
release builds also set the libretro log filter to `Level::Info` with
`logging_initialized = true` and pre-format filtering to prevent hot-loop
`LOG_DEBUG` stderr spam. The generic `ARM_DynCom` interpreter also tracks
`current_page_table` per core (skipping redundant `ClearInstructionCache()` on
unchanged `SetPageTable()` calls), isolates a lazy 24 MiB `trans_cache_buf` and
direct-mapped L1 + L2 `instruction_cache` per core, skips GDB breakpoint checks
on Emscripten, uses a single WASM-friendly `switch` dispatch with block-boundary
cycle checks, devirtualizes hot addressing/shifter helpers, and uses cached
`PageTable::pointers` fastmem for little-endian intra-page RAM loads/stores with
safe fallback on MMIO, non-`Memory` pages, and page crossings.
`.github/rpg-runtime/expose-content-io-asyncify.py`
exposes `Module.retromContentIOAsyncify` / `Module.retromWhenAsyncifyDone`,
installs a rewind-safe `doReadv` (with `growMemViews()` refresh), suppresses
premature `MainLoop.resume()` while `Module.retromContentIOStartupPending` is
set, and routes pthread `_fd_read`/`_fd_pread` calls through
`Module.retromContentFdRead` / `Module.retromContentFdPread` without deadlocking
`proxyToMainThread`.

Build with Python 3, Git, Docker, a C compiler, Node.js, and 7-Zip installed.
Emscripten is selected by immutable image digest in the candidate build script.
Azahar also requires CMake 3.26 or newer; CI uses 3.31.6. Set
`RETROM_CMAKE_ROOT` to the installation directory containing `bin/cmake`.
Initialize recursive Git submodules before building.

```sh
python3 -m unittest discover -s .github/rpg-runtime -p 'test_*.py'
bash .github/rpg-runtime/build-candidate.sh .cache/candidate
```

The candidate output directory must be empty. Source fingerprints cover tracked and
untracked source, including initialized submodules, while ignoring generated caches.
A dirty candidate is for local PFB validation only. Release packaging requires a
clean candidate at the tag commit and validates every declared file and checksum.

CI builds the same candidate and uploads it for review. The release workflow only
publishes existing annotated tags reachable from the maintenance branch. Product
acceptance and explicit publication authorization remain required before tagging.
