"""Exercise the installer manifest without running a compiler or changing an existing build."""
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import BuildHost


class ManifestTests(unittest.TestCase):
    """A fresh checkout and SDK-wide preconfigured builds have different ownership rules."""

    def plan(self, cached, force=False):
        """Capture the requested build, stopping before any external process can run."""
        state = Path(__file__).resolve().parents[2] / "resources/.state"
        state.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=state) as directory:
            root = Path(directory)
            (root / "build/tmp").mkdir(parents=True)
            if cached:
                (root / "build/CMakeCache.txt").write_text("CMAKE_GENERATOR:INTERNAL=Unix Makefiles\n")
            captured = {}

            def capture(args, **options):
                """Read the exact JSON passed to the builder before the installer removes it."""
                captured.update(json.loads(Path(args[args.index("--manifest") + 1]).read_text()))
                raise InterruptedError

            with patch.object(BuildHost, "ROOT", root), patch.dict(os.environ, {
                "IIMULTIMODALAGENT_ISOLATED": "ON" if force else "OFF"
            }), patch.object(BuildHost.subprocess, "run", capture), self.assertRaises(InterruptedError):
                BuildHost.build(False, root / "build/stage", "1")
            self.assertFalse(list((root / "resources/.state").glob("agent-*.json")))
            return captured

    def test_empty_build_with_temp_directories(self):
        plan = self.plan(False)
        self.assertFalse(plan.get("projectBuildDirectory"))
        self.assertEqual(Path(plan["buildRoot"]).parts[-2:], ("build", "merged"))
        self.assertNotIn("CMAKE_CXX_FLAGS", plan["project"]["cache"])

    def test_preserve_sdk_wide_generator_and_install_manifest(self):
        plan = self.plan(True)
        self.assertTrue(plan["projectBuildDirectory"])
        self.assertIn(plan["kits"][0].get("generator", ""), ("", "Unix Makefiles"))
        self.assertNotIn("buildRoot", plan)

    def test_explicit_isolation_ignores_existing_cache(self):
        plan = self.plan(True, True)
        self.assertFalse(plan.get("projectBuildDirectory"))
        self.assertIn("buildRoot", plan)


if __name__ == "__main__":
    unittest.main()
