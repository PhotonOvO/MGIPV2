"""A007/A101: direct dependencies of GPU execution services, independent of presentation."""
from pathlib import Path
import re
import sys

HEADERS = {"GPURuntime.h", "FrameContext.h", "FrameScheduler.h",
           "TransientAllocator.h", "UploadManager.h"}
SOURCES = HEADERS | {"FrameScheduler.cpp", "TransientAllocator.cpp", "UploadManager.cpp"}
INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)', re.M)


def violations(text):
    text = re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)
    for name in INCLUDE.findall(text):
        parts = Path(name.replace("\\", "/")).parts
        if parts and parts[0] == "..":
            parts = parts[1:]
        if len(parts) == 2 and parts[0] in ("common", "rhi") and parts[1].endswith(".h"):
            continue
        if len(parts) == 1 and (parts[0] in HEADERS or "." not in parts[0]):
            continue
        yield "unexpected dependency " + name
    for match in re.finditer(r"\b(waitIdle|initSurface|createSwapchain|ImGui|GPUDrivenRenderer|RenderDevice|Presentation)\b", text):
        yield "forbidden runtime dependency " + match[0]


def main():
    errors = []
    for name in sorted(SOURCES):
        path = Path("render") / name
        errors.extend(f"{path}: {error}" for error in violations(path.read_text(encoding="utf8")))
    print("\n".join(errors) or "PASS: GPURuntime direct dependencies")
    return int(bool(errors))


if __name__ == "__main__":
    sys.exit(main())
