import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from ensure_openrc_services import DEFAULT_SERVICES, ensure_services


class EnsureOpenRCServicesTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.init_dir = self.root / "etc/init.d"
        self.init_dir.mkdir(parents=True)
        for service in DEFAULT_SERVICES:
            (self.init_dir / service).write_text("#!/sbin/openrc-run\n", encoding="utf-8")

    def tearDown(self):
        self.temp.cleanup()

    def test_creates_all_required_links_with_expected_targets(self):
        links = ensure_services(self.root)
        self.assertEqual([link.name for link in links], list(DEFAULT_SERVICES))
        for service, link in zip(DEFAULT_SERVICES, links):
            self.assertTrue(link.is_symlink())
            self.assertEqual(str(link.readlink()), f"../../init.d/{service}")
            self.assertEqual(link.resolve(strict=True), (self.init_dir / service).resolve())

    def test_is_idempotent(self):
        first = ensure_services(self.root)
        second = ensure_services(self.root)
        self.assertEqual(first, second)

    def test_rejects_wrong_symlink_target(self):
        runlevel = self.root / "etc/runlevels/default"
        runlevel.mkdir(parents=True)
        (runlevel / "networkmanager").symlink_to("../../init.d/sshd")
        with self.assertRaisesRegex(ValueError, "incorrect OpenRC symlink"):
            ensure_services(self.root, ("networkmanager",))


    def test_accepts_absolute_symlink_target_inside_rootfs(self):
        runlevel = self.root / "etc/runlevels/default"
        runlevel.mkdir(parents=True)
        (runlevel / "sshd").symlink_to("/etc/init.d/sshd")
        links = ensure_services(self.root, ("sshd",))
        self.assertEqual(links, [runlevel / "sshd"])
        self.assertEqual(str((runlevel / "sshd").readlink()), "/etc/init.d/sshd")

    def test_accepts_relative_symlink_with_equivalent_path(self):
        runlevel = self.root / "etc/runlevels/default"
        runlevel.mkdir(parents=True)
        (runlevel / "sshd").symlink_to("../../init.d/./sshd")
        ensure_services(self.root, ("sshd",))

    def test_rejects_absolute_symlink_target_missing_inside_rootfs(self):
        runlevel = self.root / "etc/runlevels/default"
        runlevel.mkdir(parents=True)
        (runlevel / "sshd").symlink_to("/etc/init.d/missing")
        with self.assertRaisesRegex(FileNotFoundError, "missing path inside rootfs"):
            ensure_services(self.root, ("sshd",))

    def test_rejects_relative_symlink_that_escapes_rootfs(self):
        runlevel = self.root / "etc/runlevels/default"
        runlevel.mkdir(parents=True)
        (runlevel / "sshd").symlink_to("../../../../../../tmp/sshd")
        with self.assertRaisesRegex(ValueError, "escapes"):
            ensure_services(self.root, ("sshd",))

    def test_rejects_regular_file_at_runlevel_entry(self):
        runlevel = self.root / "etc/runlevels/default"
        runlevel.mkdir(parents=True)
        (runlevel / "sshd").write_text("not a symlink", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "not a symlink"):
            ensure_services(self.root, ("sshd",))

    def test_fails_when_init_script_is_missing(self):
        (self.init_dir / "networkmanager").unlink()
        with self.assertRaisesRegex(FileNotFoundError, "networkmanager"):
            ensure_services(self.root, ("networkmanager",))

    def test_rejects_runlevel_directory_escape(self):
        outside = Path(self.temp.name).parent / f"{self.root.name}-outside"
        outside.mkdir()
        try:
            (self.root / "etc/runlevels").mkdir(parents=True)
            (self.root / "etc/runlevels/default").symlink_to("../../../../tmp/outside", target_is_directory=True)
            with self.assertRaisesRegex(ValueError, "escapes"):
                ensure_services(self.root, ("sshd",))
        finally:
            (self.root / "etc/runlevels/default").unlink(missing_ok=True)
            outside.rmdir()

    def test_rejects_broken_runlevel_directory_symlink(self):
        runlevels = self.root / "etc/runlevels"
        runlevels.mkdir(parents=True)
        (runlevels / "default").symlink_to("missing-runlevel", target_is_directory=True)
        with self.assertRaisesRegex(FileNotFoundError, "broken symlink"):
            ensure_services(self.root, ("sshd",))

    def test_rejects_init_script_escape(self):
        outside = self.root.parent / f"{self.root.name}-outside-init"
        outside.write_text("outside", encoding="utf-8")
        try:
            (self.init_dir / "sshd").unlink()
            (self.init_dir / "sshd").symlink_to("../../../tmp/outside-init")
            with self.assertRaisesRegex(ValueError, "escapes"):
                ensure_services(self.root, ("sshd",))
        finally:
            outside.unlink(missing_ok=True)


if __name__ == "__main__":
    unittest.main()
