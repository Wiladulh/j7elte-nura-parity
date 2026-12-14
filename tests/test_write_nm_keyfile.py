import importlib.util
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "write_nm_keyfile.py"
SPEC = importlib.util.spec_from_file_location("write_nm_keyfile", SCRIPT)
MODULE = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(MODULE)


class NetworkManagerKeyfileTests(unittest.TestCase):
    def test_escapes_backslash_and_leading_space(self):
        self.assertEqual(MODULE.escape_keyfile_string(" Home\\Net"), "\\sHome\\\\Net")

    def test_escapes_all_leading_spaces(self):
        self.assertEqual(MODULE.escape_keyfile_string("  Home"), "\\s\\sHome")

    def test_accepts_wpa_passphrase(self):
        MODULE.validate("Home WiFi", "correct horse battery")

    def test_accepts_64_digit_hex_psk(self):
        MODULE.validate("Home WiFi", "a" * 64)

    def test_rejects_overlong_ssid(self):
        with self.assertRaises(ValueError):
            MODULE.validate("x" * 33, "password123")

    def test_rejects_short_password(self):
        with self.assertRaises(ValueError):
            MODULE.validate("Home WiFi", "short")

    def test_rejects_trailing_space(self):
        with self.assertRaises(ValueError):
            MODULE.validate("Home WiFi ", "password123")

    def test_rejects_control_characters(self):
        with self.assertRaises(ValueError):
            MODULE.validate("Home\nWiFi", "password123")


if __name__ == "__main__":
    unittest.main()
