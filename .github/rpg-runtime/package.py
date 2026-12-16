"""Package the compiled core and its owned acceptance bridge."""
import json
from datetime import datetime, timezone
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

REQUIRED_RETROM_EXPORTS = (
    "_retrom_content_load_result",
    "_retrom_state_load_begin",
    "_retrom_state_load_result",
    "_retrom_async_ops_pending",
    "_retrom_swkbd_submit",
)


def _read_u32_leb128(data: bytes, offset: int) -> tuple[int, int]:
    result = 0
    shift = 0
    while True:
        byte = data[offset]
        offset += 1
        result |= (byte & 0x7F) << shift
        if (byte & 0x80) == 0:
            return result, offset
        shift += 7


def _wasm_export_names(wasm_bytes: bytes) -> set[str]:
    if wasm_bytes[:4] != b"\x00asm":
        raise RuntimeError("WASM_MAGIC_INVALID")
    offset = 8
    names: set[str] = set()
    while offset < len(wasm_bytes):
        section_id = wasm_bytes[offset]
        offset += 1
        section_size, offset = _read_u32_leb128(wasm_bytes, offset)
        section_end = offset + section_size
        if section_id == 7:  # Export section
            count, pos = _read_u32_leb128(wasm_bytes, offset)
            for _ in range(count):
                name_len, pos = _read_u32_leb128(wasm_bytes, pos)
                names.add(wasm_bytes[pos : pos + name_len].decode("utf-8"))
                pos += name_len + 1  # kind
                _, pos = _read_u32_leb128(wasm_bytes, pos)  # index
            break
        offset = section_end
    return names


def verify_retrom_exports(js_bytes: bytes, wasm_bytes: bytes) -> None:
    wasm_exports = _wasm_export_names(wasm_bytes)
    for symbol in REQUIRED_RETROM_EXPORTS:
        pattern = re.compile(
            rb'Module\["' + re.escape(symbol.encode("ascii")) + rb'"\]='
            + re.escape(symbol.encode("ascii")) + rb'=wasmExports\["([^"]+)"\]'
        )
        match = pattern.search(js_bytes)
        if not match:
            raise RuntimeError(f"RETROM_JS_EXPORT_MISSING:{symbol}")
        wasm_name = match.group(1).decode("utf-8")
        if wasm_name not in wasm_exports:
            raise RuntimeError(f"RETROM_WASM_EXPORT_MISSING:{symbol}:{wasm_name}")


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    output = Path(sys.argv[1]).resolve()
    if not output.is_dir() or any(output.iterdir()):
        raise RuntimeError("CANDIDATE_OUTPUT_INVALID")
    build = root / ".cache/retroarch"
    notices = (root / "license.txt").read_bytes() + b"\nRetroArch frontend:\n" + (build / "COPYING").read_bytes()
    # Preserve notices supplied by the recursive dependency tree in this build.
    for directory, dirs, files in os.walk(root / "externals"):
        dirs[:] = sorted(name for name in dirs if not name.startswith("."))
        for name in sorted(files):
            if name.upper().startswith(("LICENSE", "COPYING")):
                path = Path(directory) / name
                if path.is_file() and path.stat().st_size < 1024 * 1024:
                    notices += b"\n" + str(path.relative_to(root)).encode() + b":\n" + path.read_bytes()
    with tempfile.TemporaryDirectory(dir=root / ".cache", prefix="package-") as temporary:
        stage = Path(temporary)
        for name in ("azahar_libretro.js", "azahar_libretro.wasm"):
            shutil.copyfile(build / name, stage / name)
        subprocess.run([sys.executable, str(root / ".github/rpg-runtime/expose-content-io-asyncify.py"),
                        str(stage / "azahar_libretro.js")], check=True)
        verify_retrom_exports(
            (stage / "azahar_libretro.js").read_bytes(),
            (stage / "azahar_libretro.wasm").read_bytes(),
        )
        (stage / "build.json").write_text(json.dumps({"minimumEJSVersion": "4.3.0", "version": "retrom-content-result-v1"}) + "\n")
        shutil.copyfile(root / "config/core.json", stage / "core.json")
        (stage / "license.txt").write_bytes(notices)
        for path in stage.iterdir():
            path.chmod(0o644)
            os.utime(path, (0, 0))
        subprocess.run(["7z", "a", "-mtm=off", "-mta=off", "-mtc=off", "-bd", "-bso0", "-bsp0", "-t7z",
                        str(output / "azahar-thread-wasm.data"), *sorted(p.name for p in stage.iterdir())], cwd=stage, check=True)
    (output / "LICENSE").write_bytes(notices)
    timestamp = datetime.fromtimestamp(1778550856, timezone.utc).isoformat()
    (output / "azahar.json").write_text(json.dumps({"core": "azahar", "buildStart": timestamp,
        "buildEnd": timestamp, "options": json.loads((root / "config/core.json").read_text())["options"]}) + "\n")
    subprocess.run([sys.executable, str(root / ".github/rpg-runtime/candidate_descriptor.py"),
                    "finalize", str(output), "--core-id", "azahar"], check=True)


if __name__ == "__main__":
    main()
