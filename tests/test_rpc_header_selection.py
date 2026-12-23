#!/usr/bin/env python3
"""Verify new and legacy RPC header selection without loading any model.

The preprocessor sees isolated stub headers, so the test cannot accidentally
use the developer's installed SDK. Temporary inputs live under resources/.
"""

import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main() -> int:
    compiler = Path(sys.argv[1])
    source = Path(sys.argv[2])
    state = source / "resources/.state"
    state.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    for name in ("CPATH", "CPLUS_INCLUDE_PATH", "C_INCLUDE_PATH"):
        env.pop(name, None)
    with tempfile.TemporaryDirectory(prefix="rpc-header-selection-", dir=state) as tmp:
        root = Path(tmp)
        module = root / "iiMultimodalAgent"
        module.mkdir()
        for name in ("Export.h", "Modalities.h"):
            (module / name).write_text("#pragma once\n")
        for name in ("iiLocalLLM.h", "MediaContent.h"):
            (root / name).write_text("#pragma once\n")
        legacy = root / "Rpc.h"
        modern = root / "iiLocalLLM/Rpc.h"
        modern.parent.mkdir()
        translation = f'#include "{source / "src/API/Inference.h"}"\n'

        def preprocess(windows: bool) -> subprocess.CompletedProcess[str]:
            args = [str(compiler), "-E", "-P", "-x", "c++", "-nostdinc", "-nostdinc++", "-I", str(root)]
            if windows:
                args.append("-D_WIN32=1")
            else:
                args.append("-U_WIN32")
            return subprocess.run(args + ["-"], input=translation, text=True, capture_output=True, env=env, timeout=15)

        legacy.write_text("int legacy_rpc_header_selected;\n")
        old = preprocess(False)
        assert old.returncode == 0 and "legacy_rpc_header_selected" in old.stdout, old.stderr
        rejected = preprocess(True)
        assert rejected.returncode != 0 and "namespaced RPC header on Windows" in rejected.stderr
        modern.write_text("int modern_rpc_header_selected;\n")
        for windows in (False, True):
            selected = preprocess(windows)
            assert selected.returncode == 0 and "modern_rpc_header_selected" in selected.stdout, selected.stderr
            assert "legacy_rpc_header_selected" not in selected.stdout
    print("RPC header selection passed for modern and legacy packages")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
