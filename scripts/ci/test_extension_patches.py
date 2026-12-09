import subprocess
import tempfile
import unittest
from pathlib import Path


class ExtensionPatchCheckTest(unittest.TestCase):
    def test_patch_policy_by_source(self):
        script = Path(__file__).resolve().parents[1] / "check_extension_patches.cmake"
        local = "duckdb_extension_load(example SOURCE_DIR local)"
        remote = "duckdb_extension_load(example GIT_URL upstream GIT_TAG version)"
        applying = "duckdb_extension_load(example GIT_URL upstream GIT_TAG version APPLY_PATCHES)"
        cases = [
            ([local], True, ""),
            ([remote], False, ""),
            ([applying], True, ""),
            ([remote], True, "no APPLY_PATCHES"),
            ([applying], False, "no patches"),
            ([local, applying], True, ""),
            ([local, remote], True, "no APPLY_PATCHES"),
            ([applying, remote], True, "no APPLY_PATCHES"),
            ([], True, "no APPLY_PATCHES"),
        ]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "extensions").mkdir()
            for name in (
                "external_extensions",
                "in_tree_extensions",
                "out_of_tree_extensions",
                "rust_based_extensions",
                "extensions/test-utils",
            ):
                (root / (name + ".cmake")).touch()
            patches = root / "patches"
            (patches / "example").mkdir(parents=True)
            patch = patches / "example" / "change.patch"
            for configs, has_patch, error in cases:
                with self.subTest(configs=configs, has_patch=has_patch):
                    (root / "bundled_extensions.cmake").write_text("\n".join(configs))
                    if has_patch:
                        patch.touch()
                    elif patch.exists():
                        patch.unlink()
                    result = subprocess.run(
                        ["cmake", f"-DCONFIG_DIR={root}", f"-DPATCH_DIR={patches}", "-P", str(script)],
                        capture_output=True,
                        text=True,
                    )
                    self.assertEqual(result.returncode == 0, not error, result.stderr)
                    if error:
                        self.assertIn(error, result.stderr)
