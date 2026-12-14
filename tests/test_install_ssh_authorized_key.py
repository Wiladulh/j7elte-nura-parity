import base64
import importlib.util
import os
import struct
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "install_ssh_authorized_key.py"
SPEC = importlib.util.spec_from_file_location("install_ssh_authorized_key", SCRIPT)
MODULE = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(MODULE)
BLOB = struct.pack(">I", len(b"ssh-ed25519")) + b"ssh-ed25519" + b"\x01" * 32
KEY = "ssh-ed25519 " + base64.b64encode(BLOB).decode() + " test-key"

class SSHAuthorizedKeyTests(unittest.TestCase):
    def setUp(self):
        self.tempdir = tempfile.TemporaryDirectory()
        self.rootfs = Path(self.tempdir.name)
        (self.rootfs / "etc").mkdir()
        self.passwd = self.rootfs / "etc/passwd"
        self.passwd.write_text(f"user:x:{os.getuid()}:{os.getgid()}:User:/home/user:/bin/sh\n", encoding="utf-8")

    def tearDown(self):
        self.tempdir.cleanup()

    def test_installs_key_with_secure_modes_and_account_owner(self):
        path = MODULE.install_authorized_key(self.rootfs, "user", KEY)
        self.assertEqual(path.read_text(encoding="utf-8"), KEY + "\n")
        self.assertEqual(path.stat().st_mode & 0o777, 0o600)
        self.assertEqual((path.stat().st_uid, path.stat().st_gid), (os.getuid(), os.getgid()))
        self.assertEqual(path.parent.stat().st_mode & 0o777, 0o700)
        self.assertEqual(path.parent.parent.stat().st_mode & 0o777, 0o755)
        self.assertEqual((path.parent.parent.stat().st_uid, path.parent.parent.stat().st_gid), (os.getuid(), os.getgid()))

    def test_preserves_existing_keys_without_duplicate(self):
        path = MODULE.install_authorized_key(self.rootfs, "user", KEY)
        other = "ssh-ed25519 " + base64.b64encode(BLOB).decode() + " other"
        path.write_text(other + "\n", encoding="utf-8")
        MODULE.install_authorized_key(self.rootfs, "user", KEY)
        MODULE.install_authorized_key(self.rootfs, "user", KEY)
        self.assertEqual(path.read_text(encoding="utf-8").splitlines(), [other, KEY])

    def test_uses_home_directory_from_passwd(self):
        self.passwd.write_text(f"user:x:{os.getuid()}:{os.getgid()}:User:/srv/nura-user:/bin/sh\\n", encoding="utf-8")
        path = MODULE.install_authorized_key(self.rootfs, "user", KEY)
        self.assertEqual(path, self.rootfs / "srv/nura-user/.ssh/authorized_keys")
        self.assertTrue(path.is_file())

    def test_rejects_missing_account(self):
        with self.assertRaises(ValueError):
            MODULE.install_authorized_key(self.rootfs, "missing", KEY)

    def test_rejects_unsupported_key_type(self):
        with self.assertRaises(ValueError):
            MODULE.install_authorized_key(self.rootfs, "user", "ssh-dss AAAA test")

    def test_rejects_key_blob_type_mismatch(self):
        bad = "ssh-rsa " + base64.b64encode(BLOB).decode() + " test"
        with self.assertRaises(ValueError):
            MODULE.install_authorized_key(self.rootfs, "user", bad)

    def test_rejects_home_directory_escape(self):
        self.passwd.write_text(f"user:x:{os.getuid()}:{os.getgid()}:User:/../../outside:/bin/sh\n", encoding="utf-8")
        with self.assertRaises(ValueError):
            MODULE.install_authorized_key(self.rootfs, "user", KEY)

    def test_rejects_authorized_keys_symlink(self):
        ssh = self.rootfs / "home/user/.ssh"
        ssh.mkdir(parents=True)
        outside = self.rootfs / "outside"
        outside.write_text("", encoding="utf-8")
        (ssh / "authorized_keys").symlink_to(outside)
        with self.assertRaises(ValueError):
            MODULE.install_authorized_key(self.rootfs, "user", KEY)

if __name__ == "__main__":
    unittest.main()
