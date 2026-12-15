#!/usr/bin/env python3
"""Expose Azahar's Asyncify runtime and hybrid main/pthread fd_read+fd_pread Content I/O bridge."""

from __future__ import annotations

import re
import sys
from pathlib import Path

ASYNCIFY_MARKER = b"var Asyncify={"
RESUME_MARKER = b'if(typeof MainLoop!="undefined"&&MainLoop.func){MainLoop.resume()}'
READV_MARKER = (
    b"var doReadv=(stream,iov,iovcnt,offset)=>{"
    b"var ret=0;for(var i=0;i<iovcnt;i++){"
    b"var ptr=(growMemViews(),HEAPU32)[iov>>>2>>>0];"
    b"var len=(growMemViews(),HEAPU32)[iov+4>>>2>>>0];iov+=8;"
    b"var curr=FS.read(stream,(growMemViews(),HEAP8),ptr,len,offset);"
    b"if(curr<0)return-1;ret+=curr;if(curr<len)break;"
    b'if(typeof offset!="undefined"){offset+=curr}}return ret};'
)
READV_REPLACEMENT = (
    b"var retromReadvState=null;var retromPreadFallbackChain=Promise.resolve();"
    b"var doReadv=(stream,iov,iovcnt,offset)=>{"
    b"var ret=0,i=0;"
    b"if(Asyncify.state===Asyncify.State.Rewinding&&retromReadvState){"
    b"i=retromReadvState.i;ret=retromReadvState.ret;iov+=i*8;"
    b'if(typeof offset!="undefined")offset+=ret;'
    b"retromReadvState=null"
    b"}else if(!Asyncify.currData){retromReadvState=null}"
    b"for(;i<iovcnt;i++){"
    b"var ptr=(growMemViews(),HEAPU32)[iov>>>2>>>0];"
    b"var len=(growMemViews(),HEAPU32)[iov+4>>>2>>>0];iov+=8;"
    b"var pos=stream.position;"
    b"var curr=FS.read(stream,(growMemViews(),HEAP8),ptr,len,offset);"
    b"if(Asyncify.state===Asyncify.State.Unwinding){"
    b'if(typeof offset=="undefined")stream.position=pos;'
    b"retromReadvState={i,ret};return 0"
    b"}"
    b'if(curr<0){if(typeof offset=="undefined")stream.position=pos;return-1}'
    b"ret+=curr;if(curr<len)break;"
    b'if(typeof offset!="undefined"){offset+=curr}'
    b"}return ret};"
)
FD_READ_MARKER = b"function _fd_read(fd,iov,iovcnt,pnum){"
FD_PREAD_MARKER = b"function _fd_pread(fd,iov,iovcnt,offset,pnum){"
MAIN_MESSAGE_MARKER = b"var cmd=d.cmd;if(d.targetThread&&d.targetThread!=_pthread_self())"
AL_STATE_MARKER = b"case 4112:return src.state;"
AL_PROCESSED_MARKER = (
    b"case 4118:if(src.bufQueue.length===1&&src.bufQueue[0].id===0||src.looping){return 0}return src.bufsProcessed;"
)
AL_BUF_START_MARKER = (
    b"if(!isFinite(src.bufStartTime)){src.bufStartTime=currentTime-src.bufOffset/src.playbackRate;src.bufOffset=0}"
)
AL_BUF_START_REPLACEMENT = (
    b"if(!isFinite(src.bufStartTime)){"
    b"var preRoll=0;"
    b"if(src.type===4137&&src.bufOffset===0&&src.bufQueue[0]&&src.bufQueue[0].audioBuf){"
    b"var totalBufs=Math.max(0,Object.keys(AL.buffers).length-1);"
    b"preRoll=Math.min(.048,totalBufs*src.bufQueue[0].audioBuf.duration*.375)}"
    b"src.bufStartTime=currentTime+preRoll-src.bufOffset/src.playbackRate;src.bufOffset=0}"
)
AL_BUF_OFFSET_QUEUE_MARKER = (
    b"else if(src.audioQueue[0]){src.bufOffset=(currentTime-src.audioQueue[0]._startTime)*src.playbackRate}"
)
AL_BUF_OFFSET_QUEUE_REPLACEMENT = (
    b"else if(src.audioQueue[0]){src.bufOffset=Math.max(0,(currentTime-src.audioQueue[0]._startTime)*src.playbackRate)}"
)
AL_BUF_OFFSET_FALLBACK_MARKER = (
    b"if(currentTime<nextStartTime){src.bufOffset=(currentTime-src.bufStartTime)*src.playbackRate;break}"
)
AL_BUF_OFFSET_FALLBACK_REPLACEMENT = (
    b"if(currentTime<nextStartTime){src.bufOffset=Math.max(0,(currentTime-src.bufStartTime)*src.playbackRate);break}"
)


def patch_payload(payload: bytes) -> bytes:
    if payload.count(ASYNCIFY_MARKER) != 1 or b"retromContentIOAsyncify" in payload:
        raise ValueError("EMULATORJS_RUNTIME_ASYNCIFY_INVALID:marker")
    if b"StackSize:65536," not in payload:
        raise ValueError("EMULATORJS_RUNTIME_ASYNCIFY_STACK_SIZE_INVALID")
    if not re.search(rb"importPattern=/\^\([^)]*\bfd_read\b[^)]*\)\$/", payload):
        raise ValueError("EMULATORJS_RUNTIME_ASYNCIFY_FD_READ_MISSING")
    if not re.search(rb"importPattern=/\^\([^)]*\bfd_pread\b[^)]*\)\$/", payload):
        raise ValueError("EMULATORJS_RUNTIME_ASYNCIFY_FD_PREAD_MISSING")
    if b'Module["HEAPU8"]=HEAPU8=' not in payload:
        raise ValueError("EMULATORJS_RUNTIME_HEAPU8_MISSING")
    if b'Module["_retrom_async_ops_pending"]=' not in payload:
        raise ValueError("EMULATORJS_RUNTIME_ASYNC_OPS_PENDING_MISSING")

    payload = payload.replace(
        ASYNCIFY_MARKER,
        b'Module["retromContentIOAsyncify"]=()=>Asyncify;'
        b'Module["retromWhenAsyncifyDone"]=()=>Asyncify.currData?Asyncify.whenDone():Promise.resolve();'
        b"var Asyncify={",
        1,
    )

    if payload.count(RESUME_MARKER) != 1:
        raise ValueError("EMULATORJS_RUNTIME_ASYNCIFY_INVALID:resume")
    payload = payload.replace(
        RESUME_MARKER,
        b'if(typeof MainLoop!="undefined"&&MainLoop.func&&!Module.retromContentIOStartupPending){MainLoop.resume()}',
        1,
    )

    if payload.count(READV_MARKER) != 1:
        raise ValueError("EMULATORJS_RUNTIME_ASYNCIFY_INVALID:readv")
    payload = payload.replace(READV_MARKER, READV_REPLACEMENT, 1)

    read_pos = payload.find(FD_READ_MARKER)
    read_proxy = re.match(
        rb"if\(ENVIRONMENT_IS_PTHREAD\)return proxyToMainThread\([0-9]+,[0-9]+,[0-9]+,fd,iov,iovcnt,pnum\);",
        payload[read_pos + len(FD_READ_MARKER):] if read_pos >= 0 else b"",
    )
    if payload.count(FD_READ_MARKER) != 1 or read_proxy is None:
        raise ValueError("EMULATORJS_RUNTIME_WORKER_READ_INVALID")
    read_start = read_pos + len(FD_READ_MARKER)
    payload = (
        payload[:read_start]
        + b"if(ENVIRONMENT_IS_PTHREAD){var control=new Int32Array(new SharedArrayBuffer(8));"
        + b'postMessage({cmd:"retromContentRead",fd,iov,iovcnt,pnum,control:control.buffer});'
        + b"while(Atomics.load(control,0)===0)Atomics.wait(control,0,0);"
        + b"return Atomics.load(control,1)}"
        + payload[read_start + len(read_proxy.group()):]
    )

    pread_pos = payload.find(FD_PREAD_MARKER)
    pread_proxy = re.match(
        rb"if\(ENVIRONMENT_IS_PTHREAD\)return proxyToMainThread\([0-9]+,[0-9]+,[0-9]+,fd,iov,iovcnt,offset,pnum\);",
        payload[pread_pos + len(FD_PREAD_MARKER):] if pread_pos >= 0 else b"",
    )
    if payload.count(FD_PREAD_MARKER) != 1 or pread_proxy is None:
        raise ValueError("EMULATORJS_RUNTIME_WORKER_PREAD_INVALID")
    pread_start = pread_pos + len(FD_PREAD_MARKER)
    payload = (
        payload[:pread_start]
        + b"if(ENVIRONMENT_IS_PTHREAD){var off=bigintToI53Checked(offset);if(isNaN(off))return 61;"
        + b"var control=new Int32Array(new SharedArrayBuffer(8));"
        + b'postMessage({cmd:"retromContentRead",fd,iov,iovcnt,offset:off,pnum,control:control.buffer});'
        + b"while(Atomics.load(control,0)===0)Atomics.wait(control,0,0);"
        + b"return Atomics.load(control,1)}"
        + payload[pread_start + len(pread_proxy.group()):]
    )

    if payload.count(MAIN_MESSAGE_MARKER) != 1:
        raise ValueError("EMULATORJS_RUNTIME_MAIN_READ_INVALID")
    payload = payload.replace(
        MAIN_MESSAGE_MARKER,
        b'var cmd=d.cmd;if(cmd==="retromContentRead"){'
        b"var control=new Int32Array(d.control);"
        b'var hasOffset=typeof d.offset==="number";'
        b"Promise.resolve().then(()=>{"
        b"growMemViews();"
        b'if(hasOffset&&typeof Module.retromContentFdPread==="function"){'
        b"return Module.retromContentFdPread(d.fd,d.iov>>>0,d.iovcnt,d.offset,d.pnum>>>0)}"
        b'if(typeof Module.retromContentFdRead==="function"){'
        b"var run=()=>{growMemViews();"
        b"if(!hasOffset)return Module.retromContentFdRead(d.fd,d.iov>>>0,d.iovcnt,d.pnum>>>0);"
        b"var stream=FS.streams?.[d.fd];if(!stream)return null;"
        b"var saved=stream.position;stream.position=d.offset;"
        b"return Promise.resolve(Module.retromContentFdRead(d.fd,d.iov>>>0,d.iovcnt,d.pnum>>>0))"
        b".finally(()=>{stream.position=saved})};"
        b"var next=retromPreadFallbackChain.then(run,run);"
        b"retromPreadFallbackChain=next.then(()=>{},()=>{});"
        b"return next}"
        b"return null"
        b"}).then(result=>result==null?(hasOffset?_fd_pread(d.fd,d.iov,d.iovcnt,BigInt(d.offset),d.pnum):_fd_read(d.fd,d.iov,d.iovcnt,d.pnum)):result)"
        b".then(result=>{Atomics.store(control,1,result);Atomics.store(control,0,1);Atomics.notify(control,0)},"
        b"error=>{err(error);Atomics.store(control,1,29);Atomics.store(control,0,1);Atomics.notify(control,0)});"
        b"return}if(d.targetThread&&d.targetThread!=_pthread_self())",
        1,
    )

    if payload.count(AL_STATE_MARKER) != 1:
        raise ValueError("EMULATORJS_RUNTIME_OPENAL_STATE_INVALID")
    payload = payload.replace(
        AL_STATE_MARKER,
        b"case 4112:if(src.state===4114)AL.updateSourceTime(src);return src.state;",
        1,
    )
    if payload.count(AL_PROCESSED_MARKER) != 1:
        raise ValueError("EMULATORJS_RUNTIME_OPENAL_PROCESSED_INVALID")
    payload = payload.replace(
        AL_PROCESSED_MARKER,
        b"case 4118:if(src.bufQueue.length===1&&src.bufQueue[0].id===0||src.looping){return 0}"
        b"if(src.state===4114)AL.updateSourceTime(src);return src.bufsProcessed;",
        1,
    )
    if payload.count(AL_BUF_START_MARKER) != 1:
        raise ValueError("EMULATORJS_RUNTIME_OPENAL_START_TIME_INVALID")
    payload = payload.replace(AL_BUF_START_MARKER, AL_BUF_START_REPLACEMENT, 1)
    if payload.count(AL_BUF_OFFSET_QUEUE_MARKER) != 1:
        raise ValueError("EMULATORJS_RUNTIME_OPENAL_OFFSET_QUEUE_INVALID")
    payload = payload.replace(AL_BUF_OFFSET_QUEUE_MARKER, AL_BUF_OFFSET_QUEUE_REPLACEMENT, 1)
    if payload.count(AL_BUF_OFFSET_FALLBACK_MARKER) != 1:
        raise ValueError("EMULATORJS_RUNTIME_OPENAL_OFFSET_FALLBACK_INVALID")
    payload = payload.replace(AL_BUF_OFFSET_FALLBACK_MARKER, AL_BUF_OFFSET_FALLBACK_REPLACEMENT, 1)
    return payload


def main() -> None:
    if len(sys.argv) != 2:
        raise SystemExit("EMULATORJS_RUNTIME_ASYNCIFY_INVALID")
    path = Path(sys.argv[1])
    try:
        patched = patch_payload(path.read_bytes())
    except ValueError as error:
        raise SystemExit(str(error)) from error
    path.write_bytes(patched)


if __name__ == "__main__":
    main()
