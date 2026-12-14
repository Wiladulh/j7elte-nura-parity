import importlib.util
import os
import tempfile
import unittest
from pathlib import Path


MODULE_PATH = Path(__file__).resolve().parents[1] / "scripts" / "resolve_rootfs_path.py"
SPEC = importlib.util.spec_from_file_location("resolve_rootfs_path", MODULE_PATH)
MODULE = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(MODULE)


class ResolveRootfsPathTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)

    def tearDown(self):
        self.temp.cleanup()

    def test_absolute_symlink_resolves_inside_rootfs(self):
        target = self.root / "usr/lib/j7elte/tool"
        target.parent.mkdir(parents=True)
        target.write_text("binary")
        link = self.root / "usr/bin/tool"
        link.parent.mkdir(parents=True)
        link.symlink_to("/usr/lib/j7elte/tool")

        self.assertEqual(MODULE.resolve(str(self.root), "/usr/bin/tool"), str(target))

    def test_relative_symlink_resolves_inside_rootfs(self):
        target = self.root / "lib/firmware/modem.bin"
        target.parent.mkdir(parents=True)
        target.write_bytes(b"firmware")
        link = self.root / "usr/share/modem.bin"
        link.parent.mkdir(parents=True)
        link.symlink_to("../../lib/firmware/modem.bin")

        self.assertEqual(
            MODULE.resolve(str(self.root), "/usr/share/modem.bin"), str(target)
        )

    def test_rejects_symlink_escape(self):
        outside = Path(self.temp.name).parent / "outside-rootfs-target"
        link = self.root / "escape"
        link.symlink_to("../../outside-rootfs-target")
        try:
            with self.assertRaises(ValueError):
                MODULE.resolve(str(self.root), "/escape")
        finally:
            if outside.exists():
                outside.unlink()

    def test_missing_target_fails(self):
        with self.assertRaises(FileNotFoundError):
            MODULE.resolve(str(self.root), "/usr/bin/missing")


if __name__ == "__main__":
    unittest.main()
