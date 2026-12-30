#!/usr/bin/env python3
"""Generate an ephemeral iiSDKBuilder manifest and return the actual CTest directory."""
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def build(consumer, prefix, jobs):
    """Preserve the SDK-wide build/install manifest location unless an isolated kit is requested."""
    sdk = Path(os.environ.get("IISDK_ROOT", Path.home() / ".local/SDK"))
    builder = os.getenv("IISDK_BUILDER") or shutil.which("iisdk-builder") or sdk / "iiSDKBuilder/bin/iisdk-builder"
    mode = {"Darwin": "macos", "Linux": "linux", "Windows": "windows"}[platform.system()]
    # install_all.py configures build/ before entering this script and reads its install_manifest.
    # On a fresh checkout the builder must own an isolated tree, even if build/tmp already exists.
    isolated = (consumer or not (ROOT / "build/CMakeCache.txt").is_file() or
                os.getenv("IIMULTIMODALAGENT_ISOLATED", "OFF").upper() in {"ON", "YES", "TRUE", "1"})
    source = ROOT / "tests/consumer" if consumer else ROOT
    name = "iiMultimodalAgentConsumer" if consumer else "iiMultimodalAgent"
    output = ROOT / "build" / ("consumer" if consumer else "merged" if isolated else "iiSDKBuilder")
    qt = os.getenv("QT_PREFIX_PATH") or os.getenv("QT_PREFIX")
    if not qt and mode == "macos":
        qt = next((str(p) for p in (Path("/Volumes/Archive/Qt/6.8.3/macos"),
                                    Path("/Volumes/Storage/Qt/6.8.3/macos")) if p.is_dir()), None)
    prefixes = [str(prefix)] if consumer else []
    if qt:
        prefixes.append(qt)
    prefixes.extend(s for s in os.getenv("CMAKE_PREFIX_PATH", "").replace(os.pathsep, ";").split(";") if s)
    prefixes += [str(sdk / module) for module in ("iiSDKCore", "iiFileProvider", "iiDecision", "iiNetwork",
                 "iiJson", "iiLocalLLM", "iiLocalDiffusion", "iiAudioGen", "iiVoiceOver", "iiGPU")]
    if mode == "macos" and Path("/opt/homebrew").is_dir():
        prefixes.append("/opt/homebrew")
    cache = {"BUILD_TESTING": "ON", "CMAKE_CXX_SCAN_FOR_MODULES": "OFF",
             "CMAKE_FIND_USE_PACKAGE_REGISTRY": "OFF", "CMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY": "OFF"}
    if consumer:
        cache["IIMULTIMODALAGENT_TEST_BUNDLED_VOICE"] = "OFF"
        cache["iiMultimodalAgent_DIR"] = str(prefix / "lib/cmake/iiMultimodalAgent")
        cache["iiAgentHarness_DIR"] = str(prefix / "lib/cmake/iiAgentHarness")
    else:
        cache.update(BUILD_SHARED_LIBS="ON", CMAKE_EXPORT_COMPILE_COMMANDS="ON",
                     IIMULTIMODALAGENT_BUILD_EXAMPLE="ON", Python3_EXECUTABLE=sys.executable,
                     IIMULTIMODALAGENT_BUILD_PYTHON=os.getenv("IIMULTIMODALAGENT_BUILD_PYTHON", "ON"))
        if os.getenv("PYBIND11_PREFIX"):
            prefixes.append(os.environ["PYBIND11_PREFIX"])
        # install.sh runs automated offline tests only. Real models stay an explicit host opt-in.
        for option in ("GGUF", "CHAT_GGUF", "VISION_PACKAGE", "IMAGE", "AUDIO_PACKAGE", "AUDIO",
                       "AGENT_CATALOG", "AGENT_MODEL", "MLX_MODEL", "LVRS_DIR"):
            cache["IIMULTIMODALAGENT_TEST_" + option] = ""
        cache["IIMULTIMODALAGENT_TEST_RAG_INFERENCE"] = "OFF"
    kit = {"id": "host", "platform": mode, "prefixes": list(dict.fromkeys(prefixes))}
    if mode == "macos":
        kit["architecture"] = platform.machine()
    # iiSDKBuilder validates the source and uses the original generator for a direct build.
    if isolated and shutil.which("ninja"):
        kit["generator"] = "Ninja"
    manifest = {"schema": 1, "mode": "library", "configuration": "Release", "kits": [kit],
                "project": {"name": name, "source": str(source), "targets": [], "cache": cache},
                "timeoutSeconds": 16200}
    if isolated:
        manifest["buildRoot"] = str(output)
    else:
        manifest["projectBuildDirectory"] = True
    state = ROOT / "resources/.state"
    state.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(mode="w", dir=state, prefix="agent-", suffix=".json", delete=False) as f:
        filename = Path(f.name)
        json.dump(manifest, f)
    try:
        subprocess.run([builder, "build", "--manifest", filename, "--platform", "host", "--jobs", jobs],
                       cwd=ROOT, stdout=sys.stderr, check=True)
    finally:
        filename.unlink(missing_ok=True)
    report = json.loads((output / "report.json").read_text())
    if not report["succeeded"]:
        raise RuntimeError("iiSDKBuilder failed")
    command = next(step["arguments"] for step in report["kits"][0]["steps"] if step["phase"] == "build")
    directory = Path(command[command.index("--build") + 1]).resolve()
    if not directory.is_relative_to(ROOT / "build") or not (directory / "CTestTestfile.cmake").is_file():
        raise RuntimeError("Missing project-owned test tree")
    return directory


if __name__ == "__main__":
    print(build(sys.argv[1] == "consumer", Path(sys.argv[2]).resolve(), sys.argv[3]))
