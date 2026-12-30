"""Verify a separate C++ host consuming the staged package and existing iiSDK services."""
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
sdk = Path(os.getenv("IISDK_ROOT", Path.home() / ".local/SDK"))
builder = os.getenv("IISDK_BUILDER") or shutil.which("iisdk-builder") or sdk / "iiSDKBuilder/bin/iisdk-builder"
target = {"Darwin": "macos", "Linux": "linux", "Windows": "windows"}[platform.system()]
prefixes = [os.getenv("IISDK_PREFIX", str(root / "build/install")), os.environ["QT_PREFIX"]]
prefixes += [str(sdk / name) for name in ("iiSDKCore", "iiComputerUse", "iiAgentApplicationInterface",
    "iiLocalLLM", "iiFileProvider", "iiDecision", "iiAudioGen", "iiVoiceOver", "iiLocalDiffusion", "iiNetwork", "iiJson", "iiGPU")]
manifest = {"schema": 1, "mode": "library", "buildRoot": "../../build/composition",
            "project": {"name": "HarnessHostTests", "source": "../../example/host", "targets": [],
                        "cache": {"BUILD_TESTING": "ON", "iiMultimodalAgent_DIR":
                                  str(Path(prefixes[0]).resolve() / "lib/cmake/iiMultimodalAgent")}},
            "kits": [{"id": "consumer", "platform": target, "prefixes": prefixes}]}
(root / "resources/.state").mkdir(parents=True, exist_ok=True)
with tempfile.NamedTemporaryFile(dir=root / "resources" / ".state", prefix="host.local.", mode="w", delete=False) as stream:
    path = Path(stream.name)
    json.dump(manifest, stream)
try:
    subprocess.run([builder, "build", "--manifest", path, "--platform", "host"], check=True)
finally:
    path.unlink(missing_ok=True)
report = json.loads((root / "build/composition/report.json").read_text())
build = next(Path(step["arguments"][step["arguments"].index("--build")+1]) for step in report["kits"][0]["steps"]
             if step["phase"] == "build")
with tempfile.TemporaryDirectory(dir=root / "resources/.state") as tmp:
    env = {key: value for key, value in os.environ.items() if not key.startswith("DYLD_")}
    env.update(TMPDIR=tmp, TMP=tmp, TEMP=tmp)
    subprocess.run(["ctest", "--test-dir", build, "--output-on-failure", "--no-tests=error"], env=env, check=True)
