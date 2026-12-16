"""Unit tests for expose-content-io-asyncify.py hybrid main-thread Asyncify + pthread bridge."""

from __future__ import annotations

import importlib.util
import json
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent
REPO_ROOT = ROOT.parents[1]
SPEC = importlib.util.spec_from_file_location("expose_asyncify", ROOT / "expose-content-io-asyncify.py")
MOD = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(MOD)
PKG_SPEC = importlib.util.spec_from_file_location("azahar_package", ROOT / "package.py")
PKG_MOD = importlib.util.module_from_spec(PKG_SPEC)
assert PKG_SPEC.loader is not None
PKG_SPEC.loader.exec_module(PKG_MOD)

SAMPLE_JS = (
    b'var Module={};var ENVIRONMENT_IS_PTHREAD=false;var HEAP8,HEAPU8,HEAPU32;'
    b'var _retrom_async_ops_pending;Module["_retrom_async_ops_pending"]=_retrom_async_ops_pending=()=>0;'
    b'function updateMemoryViews(){var b=wasmMemory.buffer;HEAP8=new Int8Array(b);Module["HEAPU8"]=HEAPU8=new Uint8Array(b);HEAPU32=new Uint32Array(b)}'
    b'function growMemViews(){if(wasmMemory.buffer!=HEAP8.buffer){updateMemoryViews()}}'
    b'var Asyncify={instrumentWasmImports(imports){var importPattern=/^(fd_read|fd_pread|invoke_.*|__asyncjs__.*)$/;},'
    b'State:{Normal:0,Unwinding:1,Rewinding:2,Disabled:3},state:0,StackSize:65536,currData:null,'
    b'whenDone(){return Promise.resolve("done")},'
    b'resumeMain(){if(typeof MainLoop!="undefined"&&MainLoop.func){MainLoop.resume()}}};'
    b'var doReadv=(stream,iov,iovcnt,offset)=>{var ret=0;for(var i=0;i<iovcnt;i++){'
    b'var ptr=(growMemViews(),HEAPU32)[iov>>>2>>>0];var len=(growMemViews(),HEAPU32)[iov+4>>>2>>>0];iov+=8;'
    b'var curr=FS.read(stream,(growMemViews(),HEAP8),ptr,len,offset);if(curr<0)return-1;ret+=curr;'
    b'if(curr<len)break;if(typeof offset!="undefined"){offset+=curr}}return ret};'
    b'function _fd_pread(fd,iov,iovcnt,offset,pnum){if(ENVIRONMENT_IS_PTHREAD)return proxyToMainThread(82,0,1,fd,iov,iovcnt,offset,pnum);'
    b'iov>>>=0;iovcnt>>>=0;offset=bigintToI53Checked(offset);pnum>>>=0;try{if(isNaN(offset))return 61;'
    b'var stream=SYSCALLS.getStreamFromFD(fd);var num=doReadv(stream,iov,iovcnt,offset);'
    b'(growMemViews(),HEAPU32)[pnum>>>2>>>0]=num;return 0}catch(e){return 29}}'
    b'function _fd_read(fd,iov,iovcnt,pnum){if(ENVIRONMENT_IS_PTHREAD)return proxyToMainThread(83,0,1,fd,iov,iovcnt,pnum);'
    b'iov>>>=0;iovcnt>>>=0;pnum>>>=0;try{var stream=SYSCALLS.getStreamFromFD(fd);var num=doReadv(stream,iov,iovcnt);'
    b'(growMemViews(),HEAPU32)[pnum>>>2>>>0]=num;return 0}catch(e){return 29}}'
    b'function dispatchWorkerMessage(d){var cmd=d.cmd;if(d.targetThread&&d.targetThread!=_pthread_self()){return "forwarded"}return "other"}'
    b'var AL={buffers:{0:{id:0,audioBuf:null},1:{id:1,audioBuf:{duration:.00580498866}},2:{id:2,audioBuf:{duration:.00580498866}}},currentCtx:null,'
    b'setSourceState(src,state){src.state=state;if(state===4116){src.bufsProcessed=src.bufQueue.length;src.audioQueue.length=0}},'
    b'updateSourceTime(src){var currentTime=src.context.audioCtx.currentTime;if(src.state!==4114){return currentTime}'
    b'if(!isFinite(src.bufStartTime)){src.bufStartTime=currentTime-src.bufOffset/src.playbackRate;src.bufOffset=0}'
    b'var nextStartTime=0;while(src.audioQueue.length){var audioSrc=src.audioQueue[0];src.bufsProcessed+=audioSrc._skipCount;'
    b'nextStartTime=audioSrc._startTime+audioSrc._duration;if(currentTime<nextStartTime){break}src.audioQueue.shift();'
    b'src.bufStartTime=nextStartTime;src.bufOffset=0;src.bufsProcessed++}'
    b'if(src.bufsProcessed>=src.bufQueue.length&&!src.looping){AL.setSourceState(src,4116)}'
    b'else if(src.audioQueue[0]){src.bufOffset=(currentTime-src.audioQueue[0]._startTime)*src.playbackRate}'
    b'else{for(var i=0;i<src.bufQueue.length;i++){var buf=src.bufQueue[src.bufsProcessed];if(buf&&buf.length>0){'
    b'nextStartTime=src.bufStartTime+buf.audioBuf.duration/src.playbackRate;'
    b'if(currentTime<nextStartTime){src.bufOffset=(currentTime-src.bufStartTime)*src.playbackRate;break}'
    b'src.bufStartTime=nextStartTime}src.bufOffset=0;src.bufsProcessed++}}return currentTime},'
    b'getSourceParam(funcname,sourceId,param){if(!AL.currentCtx){return null}var src=AL.currentCtx.sources[sourceId];'
    b'if(!src){return null}switch(param){case 4112:return src.state;'
    b'case 4118:if(src.bufQueue.length===1&&src.bufQueue[0].id===0||src.looping){return 0}return src.bufsProcessed;default:return null}}};'
)


class ExposeAsyncifyTests(unittest.TestCase):
    def test_rejects_missing_fd_read_or_fd_pread_or_stack_size(self) -> None:
        for needle in (
            b"StackSize:65536,",
            b"fd_read|",
            b"fd_pread|",
            b'Module["HEAPU8"]=HEAPU8=',
            b'Module["_retrom_async_ops_pending"]=',
            b"case 4112:return src.state;",
            b"case 4118:if(src.bufQueue.length===1&&src.bufQueue[0].id===0||src.looping){return 0}return src.bufsProcessed;",
            b"if(!isFinite(src.bufStartTime)){src.bufStartTime=currentTime-src.bufOffset/src.playbackRate;src.bufOffset=0}",
        ):
            with self.assertRaises(ValueError):
                MOD.patch_payload(SAMPLE_JS.replace(needle, b""))

    def test_verify_retrom_exports_checks_js_and_wasm_sections(self) -> None:
        # Minimal valid WASM module with export section containing Xi, Yi, Zi, Wi, Vi.
        export_entries = b"".join(
            bytes([len(name)]) + name.encode("ascii") + b"\x00\x00"
            for name in ("Xi", "Yi", "Zi", "Wi", "Vi")
        )
        export_body = bytes([5]) + export_entries
        wasm = b"\x00asm\x01\x00\x00\x00" + b"\x07" + bytes([len(export_body)]) + export_body
        js = (
            b'Module["_retrom_content_load_result"]=_retrom_content_load_result=wasmExports["Xi"];'
            b'Module["_retrom_state_load_begin"]=_retrom_state_load_begin=wasmExports["Yi"];'
            b'Module["_retrom_state_load_result"]=_retrom_state_load_result=wasmExports["Zi"];'
            b'Module["_retrom_async_ops_pending"]=_retrom_async_ops_pending=wasmExports["Wi"];'
            b'Module["_retrom_swkbd_submit"]=_retrom_swkbd_submit=wasmExports["Vi"];'
        )
        PKG_MOD.verify_retrom_exports(js, wasm)
        with self.assertRaisesRegex(RuntimeError, "RETROM_JS_EXPORT_MISSING:_retrom_async_ops_pending"):
            PKG_MOD.verify_retrom_exports(js.replace(b"_retrom_async_ops_pending", b"_other"), wasm)
        with self.assertRaisesRegex(RuntimeError, "RETROM_WASM_EXPORT_MISSING:_retrom_async_ops_pending:ZZ"):
            PKG_MOD.verify_retrom_exports(js.replace(b'wasmExports["Wi"]', b'wasmExports["ZZ"]'), wasm)
        with self.assertRaisesRegex(RuntimeError, "RETROM_JS_EXPORT_MISSING:_retrom_swkbd_submit"):
            PKG_MOD.verify_retrom_exports(js.replace(b"_retrom_swkbd_submit", b"_other"), wasm)

    def test_link_mk_exports_retrom_async_ops_pending(self) -> None:
        link_mk = (REPO_ROOT / ".github/retrom/link.mk").read_text(encoding="utf-8")
        self.assertIn("_retrom_async_ops_pending", link_mk)
        self.assertIn("_retrom_swkbd_submit", link_mk)
        self.assertIn("-s ASYNCIFY_REMOVE=", link_mk)
        self.assertIn("InterpreterMainLoop*", link_mk)
        self.assertIn("InterpreterTranslate*", link_mk)
        for forbidden in ("Core::Timing", "VideoCore", "OpenGL", "Kernel::", "FileSys::", "Loader::"):
            self.assertNotIn(forbidden, link_mk)
        core_src = (REPO_ROOT / "src/citra_libretro/citra_libretro.cpp").read_text(encoding="utf-8")
        self.assertIn("int retrom_async_ops_pending(void)", core_src)
        self.assertIn("int retrom_swkbd_submit(const char* text, int button)", core_src)
        self.assertIn("retromCloseSoftwareKeyboard", core_src)
        swkbd_src = (REPO_ROOT / "src/core/frontend/applets/swkbd.cpp").read_text(encoding="utf-8")
        self.assertIn("retromOpenSoftwareKeyboard", swkbd_src)
        self.assertIn("retromShowSoftwareKeyboardError", swkbd_src)
        self.assertIn("log_filter(Common::Log::Level::Info)", core_src)
        self.assertIn("LibRetro::FlushAudio()", core_src)
        env_src = (REPO_ROOT / "src/citra_libretro/environment.cpp").read_text(encoding="utf-8")
        self.assertIn("pending_audio_samples", env_src)
        self.assertIn("SCREEN_REFRESH_RATE", env_src)
        self.assertIn("BASE_CLOCK_RATE_ARM11", env_src)
        win_src = (REPO_ROOT / "src/citra_libretro/emu_window/libretro_window.cpp").read_text(encoding="utf-8")
        self.assertIn("SCREEN_REFRESH_RATE", win_src)
        self.assertIn("BASE_CLOCK_RATE_ARM11", win_src)
        romfs_src = (REPO_ROOT / "src/core/file_sys/romfs_reader.cpp").read_text(encoding="utf-8")
        self.assertIn("cache_mutex", romfs_src)
        self.assertIn("#ifdef __EMSCRIPTEN__", romfs_src)
        log_src = (REPO_ROOT / "src/common/logging/backend.cpp").read_text(encoding="utf-8")
        self.assertIn("CheckFilter(log_class, log_level)", log_src)
        dyncom_src = (REPO_ROOT / "src/core/arm/dyncom/arm_dyncom.cpp").read_text(encoding="utf-8")
        self.assertIn("if (current_page_table == page_table)", dyncom_src)
        armstate_h = (REPO_ROOT / "src/core/arm/skyeye_common/armstate.h").read_text(encoding="utf-8")
        self.assertIn("icache_l1_ptr", armstate_h)
        armstate_cpp = (REPO_ROOT / "src/core/arm/skyeye_common/armstate.cpp").read_text(encoding="utf-8")
        self.assertIn("defined(ANDROID) || defined(__EMSCRIPTEN__)", armstate_cpp)
        interp_src = (REPO_ROOT / "src/core/arm/dyncom/arm_dyncom_interpreter.cpp").read_text(encoding="utf-8")
        self.assertIn("ARM_DYNCOM_DISPATCH_SWITCH", interp_src)
        self.assertIn("FastRead32(", interp_src)
        fs_gen_src = (REPO_ROOT / "src/video_core/shader/generator/glsl_fs_shader_gen.cpp").read_text(encoding="utf-8")
        self.assertIn("texelFetch(s, ivec2(i & 255, i >> 8), 0)", fs_gen_src)
        self.assertIn("uniform highp sampler2D texture_buffer_lut_lf;", fs_gen_src)
        gl_state_src = (REPO_ROOT / "src/video_core/renderer_opengl/gl_state.cpp").read_text(encoding="utf-8")
        self.assertIn("constexpr GLenum lut_texture_target = GL_TEXTURE_2D;", gl_state_src)
        gl_rast_src = (REPO_ROOT / "src/video_core/renderer_opengl/gl_rasterizer.cpp").read_text(encoding="utf-8")
        self.assertIn("constexpr GLsizei WEBGL_LUT_TEX_WIDTH = 256;", gl_rast_src)
        self.assertIn("glTexStorage2D(GL_TEXTURE_2D, 1, internal_format, WEBGL_LUT_TEX_WIDTH, height);", gl_rast_src)
        pica_to_gl_src = (REPO_ROOT / "src/video_core/renderer_opengl/pica_to_gl.h").read_text(encoding="utf-8")
        self.assertIn("WebGL2 does not support GL_CLAMP_TO_BORDER", pica_to_gl_src)
        tex_rt_src = (REPO_ROOT / "src/video_core/renderer_opengl/gl_texture_runtime.cpp").read_text(encoding="utf-8")
        self.assertIn("#if !defined(__EMSCRIPTEN__)\n    glSamplerParameterfv(handle, GL_TEXTURE_BORDER_COLOR", tex_rt_src)
        renderer_gl_src = (REPO_ROOT / "src/video_core/renderer_opengl/renderer_opengl.cpp").read_text(encoding="utf-8")
        self.assertNotIn("GL_TEXTURE_SWIZZLE_R", renderer_gl_src)

    def test_main_thread_rewind_and_pthread_fd_read_and_fd_pread_bridge(self) -> None:
        patched = MOD.patch_payload(SAMPLE_JS).decode("utf-8")
        self.assertIn('Module["retromContentIOAsyncify"]=()=>Asyncify;', patched)
        self.assertIn('Module["retromWhenAsyncifyDone"]=()=>Asyncify.currData?Asyncify.whenDone():Promise.resolve();', patched)
        self.assertIn('!Module.retromContentIOStartupPending', patched)

        script = r"""
const assert = require("node:assert/strict");
const vm = require("node:vm");
const patched = process.argv[1];
const sab = new SharedArrayBuffer(512);
const wasmMemory = { buffer: sab };
let resumed = 0;
const MainLoop = { func: () => {}, resume() { resumed++; } };
const streams = { 3: { position: 100 } };
const FS = { streams, read: null };
const SYSCALLS = { getStreamFromFD(fd) { return streams[fd]; } };
const bigintToI53Checked = (v) => Number(v);
const _pthread_self = () => 1;
const err = (e) => { throw e; };
const posted = [];
const postMessage = (msg) => {
  posted.push(msg);
  // Immediately satisfy worker control block as if main thread answered synchronously for pthread test.
  const c = new Int32Array(msg.control);
  Atomics.store(c, 1, 0);
  Atomics.store(c, 0, 1);
};
const ctx = vm.createContext({
  SharedArrayBuffer, Int32Array, Int8Array, Uint8Array, Uint32Array, BigInt, Number, Promise, Atomics,
  wasmMemory, MainLoop, FS, SYSCALLS, bigintToI53Checked, _pthread_self, err, postMessage,
  proxyToMainThread() { throw new Error("should not call proxyToMainThread"); },
});
vm.runInContext(patched + "\nupdateMemoryViews();\n", ctx);

// 1. Exposure + MainLoop startup suppression
assert.strictEqual(ctx.Module.retromContentIOAsyncify(), ctx.Asyncify);
ctx.Module.retromContentIOStartupPending = true;
ctx.Asyncify.resumeMain();
assert.strictEqual(resumed, 0);
ctx.Module.retromContentIOStartupPending = false;
ctx.Asyncify.resumeMain();
assert.strictEqual(resumed, 1);

// 2. Main-thread multi-iovec unwind + rewind with interleaved sync MEMFS read + growMemViews
ctx.HEAPU32[0] = 64; ctx.HEAPU32[1] = 4;
ctx.HEAPU32[2] = 80; ctx.HEAPU32[3] = 8;
streams[4] = { position: 0 };
let call = 0;
ctx.FS.read = (s, buf, ptr, len, off) => {
  if (s === streams[4]) { s.position += len; return len; }
  call++;
  if (call === 1) { s.position += 4; return 4; }
  if (call === 2) { ctx.Asyncify.state = ctx.Asyncify.State.Unwinding; s.position += 99; return 99; }
  assert.strictEqual(ptr, 80);
  assert.strictEqual(len, 8);
  assert.strictEqual(s.position, 104);
  assert.strictEqual(buf.buffer, ctx.wasmMemory.buffer);
  ctx.Asyncify.state = ctx.Asyncify.State.Normal;
  s.position += 8;
  return 8;
};
assert.strictEqual(ctx.doReadv(streams[3], 0, 2), 0);
assert.strictEqual(streams[3].position, 104);
// While main thread is sleeping (currData != null), an interleaved sync MEMFS read must NOT clobber retromReadvState!
ctx.Asyncify.currData = 12345;
ctx.Asyncify.state = ctx.Asyncify.State.Normal;
assert.strictEqual(ctx.doReadv(streams[4], 0, 1), 4);
assert.strictEqual(streams[4].position, 4);
// Simulate wasmMemory growth before rewind
const grown = new SharedArrayBuffer(1024);
new Uint8Array(grown).set(new Uint8Array(sab));
ctx.wasmMemory.buffer = grown;
ctx.Asyncify.state = ctx.Asyncify.State.Rewinding;
assert.strictEqual(ctx.doReadv(streams[3], 0, 2), 12);
ctx.Asyncify.currData = null;
assert.strictEqual(streams[3].position, 112);

// 3. Explicit-offset (fd_pread) multi-iovec unwind + rewind preserves stream.position
let pCall = 0;
ctx.FS.read = (s, _buf, ptr, len, off) => {
  pCall++;
  if (pCall === 1) { assert.strictEqual(off, 4096); return 4; }
  if (pCall === 2) { assert.strictEqual(off, 4100); ctx.Asyncify.state = ctx.Asyncify.State.Unwinding; return 77; }
  assert.strictEqual(off, 4100);
  ctx.Asyncify.state = ctx.Asyncify.State.Normal;
  return 8;
};
assert.strictEqual(ctx.doReadv(streams[3], 0, 2, 4096), 0);
assert.strictEqual(streams[3].position, 112);
ctx.Asyncify.state = ctx.Asyncify.State.Rewinding;
assert.strictEqual(ctx.doReadv(streams[3], 0, 2, 4096), 12);
assert.strictEqual(streams[3].position, 112);

// 4. Pthread _fd_read and _fd_pread post retromContentRead without calling proxyToMainThread
ctx.ENVIRONMENT_IS_PTHREAD = true;
assert.strictEqual(ctx._fd_read(3, 0, 1, 128), 0);
assert.strictEqual(ctx._fd_pread(3, 0, 1, 8192n, 132), 0);
assert.strictEqual(posted.length, 2);
assert.strictEqual(posted[0].cmd, "retromContentRead");
assert.strictEqual(posted[0].offset, undefined);
assert.strictEqual(posted[1].cmd, "retromContentRead");
assert.strictEqual(posted[1].offset, 8192);

// 5. Main-thread worker.onmessage dispatches retromContentFdPread (stateless) & retromContentFdRead & fallback
ctx.ENVIRONMENT_IS_PTHREAD = false;
const preadCalls = [];
const readCalls = [];
ctx.Module.retromContentFdPread = async (fd, iov, iovcnt, offset, pnum) => {
  preadCalls.push({ fd, iov, iovcnt, offset, pnum });
  return 0;
};
ctx.Module.retromContentFdRead = async (fd, iov, iovcnt, pnum) => {
  readCalls.push({ fd, iov, iovcnt, pnum });
  return 0;
};
(async () => {
  const c1 = new SharedArrayBuffer(8);
  ctx.dispatchWorkerMessage({ cmd: "retromContentRead", fd: 3, iov: 0, iovcnt: 1, offset: 8192, pnum: 132, control: c1 });
  const c2 = new SharedArrayBuffer(8);
  ctx.dispatchWorkerMessage({ cmd: "retromContentRead", fd: 3, iov: 0, iovcnt: 1, pnum: 128, control: c2 });
  await new Promise((r) => setTimeout(r, 20));
  assert.strictEqual(Atomics.load(new Int32Array(c1), 0), 1);
  assert.strictEqual(Atomics.load(new Int32Array(c1), 1), 0);
  assert.strictEqual(Atomics.load(new Int32Array(c2), 0), 1);
  assert.strictEqual(Atomics.load(new Int32Array(c2), 1), 0);
  assert.deepStrictEqual(preadCalls, [{ fd: 3, iov: 0, iovcnt: 1, offset: 8192, pnum: 132 }]);
  assert.deepStrictEqual(readCalls, [{ fd: 3, iov: 0, iovcnt: 1, pnum: 128 }]);
  // Fallback when retromContentFdPread is unset serializes concurrent preads without racing stream.position
  delete ctx.Module.retromContentFdPread;
  streams[3].position = 321;
  const fallbackSeenPositions = [];
  ctx.Module.retromContentFdRead = async (fd, iov, iovcnt, pnum) => {
    const startPos = streams[fd].position;
    await new Promise((r) => setTimeout(r, 15));
    assert.strictEqual(streams[fd].position, startPos, "concurrent pread raced stream.position");
    fallbackSeenPositions.push(startPos);
    streams[fd].position += 16;
    return 0;
  };
  const c3 = new SharedArrayBuffer(8);
  const c4 = new SharedArrayBuffer(8);
  ctx.dispatchWorkerMessage({ cmd: "retromContentRead", fd: 3, iov: 0, iovcnt: 1, offset: 4096, pnum: 132, control: c3 });
  ctx.dispatchWorkerMessage({ cmd: "retromContentRead", fd: 3, iov: 0, iovcnt: 1, offset: 8192, pnum: 132, control: c4 });
  await new Promise((r) => setTimeout(r, 80));
  assert.strictEqual(Atomics.load(new Int32Array(c3), 0), 1);
  assert.strictEqual(Atomics.load(new Int32Array(c4), 0), 1);
  assert.deepStrictEqual(fallbackSeenPositions, [4096, 8192]);
  assert.strictEqual(streams[3].position, 321);
  console.log(JSON.stringify({ ok: true }));
})().catch((e) => { console.error(e); process.exit(1); });
"""
        proc = subprocess.run(["node", "-e", script, patched], capture_output=True, text=True, check=True)
        self.assertEqual(json.loads(proc.stdout.strip()), {"ok": True})

    def test_openal_source_queries_refresh_time_and_preroll_streaming_sources(self) -> None:
        patched = MOD.patch_payload(SAMPLE_JS).decode("utf-8")
        script = r"""
const assert = require("node:assert/strict");
const vm = require("node:vm");
const patched = process.argv[1];
const sab = new SharedArrayBuffer(512);
const ctx = vm.createContext({
  SharedArrayBuffer, Int32Array, Int8Array, Uint8Array, Uint32Array, BigInt, Number, Promise, Atomics, Math, Object, isFinite,
  wasmMemory: { buffer: sab },
  MainLoop: { func: () => {}, resume() {} },
  FS: { streams: {}, read: null },
  SYSCALLS: { getStreamFromFD() { return null; } },
  bigintToI53Checked: (v) => Number(v),
  _pthread_self: () => 1,
  err: (e) => { throw e; },
  postMessage: () => {},
  proxyToMainThread: () => 0,
});
vm.runInContext(patched, ctx);
const AL = ctx.AL;
// Populate 22 buffers (~127.7ms total ring capacity @ 44.1kHz)
for (let i = 1; i <= 22; i++) AL.buffers[i] = { id: i, length: 256, audioBuf: { duration: 256 / 44100 } };
const audioCtx = { currentTime: 10.0 };
const src = {
  type: 4137, state: 4114, looping: false, playbackRate: 1,
  context: { audioCtx },
  bufStartTime: -Infinity, bufOffset: 0, bufsProcessed: 0,
  bufQueue: [AL.buffers[1], AL.buffers[2]],
  audioQueue: [],
};
AL.currentCtx = { sources: { 1: src } };

// 1. Streaming start applies ~47.9ms pre-roll (3/8 of 127.7ms ring, capped at 48ms) and clamps bufOffset >= 0.
AL.updateSourceTime(src);
assert.ok(src.bufStartTime > 10.045 && src.bufStartTime <= 10.048001, `unexpected preRoll bufStartTime=${src.bufStartTime}`);
assert.strictEqual(src.bufOffset, 0);

// 2. While playing, getSourceParam(4118) immediately reflects elapsed audioCtx.currentTime without waiting for QUEUE_INTERVAL.
src.audioQueue = [
  { _startTime: src.bufStartTime, _duration: 256 / 44100, _skipCount: 0 },
  { _startTime: src.bufStartTime + 256 / 44100, _duration: 256 / 44100, _skipCount: 0 },
];
audioCtx.currentTime = src.bufStartTime + 0.001;
assert.strictEqual(AL.getSourceParam("alGetSourcei", 1, 4118), 0);
assert.strictEqual(AL.getSourceParam("alGetSourcei", 1, 4112), 4114);
// Advance past first buffer: getSourceParam(4118) immediately sees 1 processed buffer.
audioCtx.currentTime = src.bufStartTime + 256 / 44100 + 0.0005;
assert.strictEqual(AL.getSourceParam("alGetSourcei", 1, 4118), 1);
assert.strictEqual(AL.getSourceParam("alGetSourcei", 1, 4112), 4114);
// Advance past second buffer: getSourceParam(4112) immediately sees AL_STOPPED (4116) and 2 processed buffers.
audioCtx.currentTime = src.bufStartTime + 2 * (256 / 44100) + 0.001;
assert.strictEqual(AL.getSourceParam("alGetSourcei", 1, 4112), 4116);
assert.strictEqual(AL.getSourceParam("alGetSourcei", 1, 4118), 2);

// 3. Static sources (4136) and paused resumes (bufOffset > 0) do NOT get streaming pre-roll.
const staticSrc = {
  type: 4136, state: 4114, looping: false, playbackRate: 1,
  context: { audioCtx },
  bufStartTime: -Infinity, bufOffset: 0, bufsProcessed: 0,
  bufQueue: [AL.buffers[1]],
  audioQueue: [{ _startTime: audioCtx.currentTime, _duration: 0.5, _skipCount: 0 }],
};
AL.updateSourceTime(staticSrc);
assert.strictEqual(staticSrc.bufStartTime, audioCtx.currentTime);

const resumedSrc = {
  type: 4137, state: 4114, looping: false, playbackRate: 1,
  context: { audioCtx },
  bufStartTime: -Infinity, bufOffset: 0.002, bufsProcessed: 0,
  bufQueue: [AL.buffers[1]],
  audioQueue: [{ _startTime: audioCtx.currentTime - 0.002, _duration: 0.5, _skipCount: 0 }],
};
AL.updateSourceTime(resumedSrc);
assert.ok(Math.abs(resumedSrc.bufStartTime - (audioCtx.currentTime - 0.002)) < 1e-9);
console.log(JSON.stringify({ ok: true }));
"""
        proc = subprocess.run(["node", "-e", script, patched], capture_output=True, text=True, check=True)
        self.assertEqual(json.loads(proc.stdout.strip()), {"ok": True})


if __name__ == "__main__":
    unittest.main()
