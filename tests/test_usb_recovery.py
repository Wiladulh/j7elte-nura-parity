import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEVICE = ROOT / "code/pmaports/device/archived/device-samsung-j7elte"
INITD = DEVICE / "j7elte-usb-recovery.initd"
PROFILE = DEVICE / "usb-recovery.nmconnection"
APKBUILD = DEVICE / "APKBUILD"
POST_INSTALL = DEVICE / "device-samsung-j7elte.post-install"
KERNEL_CONFIG = ROOT / "code/pmaports/device/archived/linux-samsung-j7elte/config-samsung-j7elte.aarch64"


class USBRecoveryTests(unittest.TestCase):
    def test_kernel_has_android_gadget_and_samsung_rndis_composite(self):
        config = KERNEL_CONFIG.read_text(encoding="utf-8")
        for option in (
            "CONFIG_USB_GADGET=y",
            "CONFIG_USB_S3C_OTGD=y",
            "CONFIG_USB_G_ANDROID=y",
            "CONFIG_USB_ANDROID_SAMSUNG_COMPOSITE=y",
        ):
            with self.subTest(option=option):
                self.assertIn(option, config)

    def test_openrc_service_enables_rndis_before_network_and_sshd(self):
        service = INITD.read_text(encoding="utf-8")
        self.assertIn("before networkmanager sshd", service)
        self.assertIn("/sys/class/android_usb/android0", service)
        self.assertIn('echo rndis > "$gadget/functions"', service)
        self.assertIn('echo 1 > "$gadget/enable"', service)
        self.assertIn("/sys/class/net/rndis0", service)

    def test_networkmanager_profile_provides_usb_dhcp_network(self):
        profile = PROFILE.read_text(encoding="utf-8")
        for setting in (
            "interface-name=rndis0",
            "autoconnect=true",
            "method=shared",
            "address1=10.77.0.1/24",
            "never-default=true",
            "method=ignore",
        ):
            with self.subTest(setting=setting):
                self.assertIn(setting, profile)

    def test_device_package_installs_and_enables_recovery_network(self):
        apkbuild = APKBUILD.read_text(encoding="utf-8")
        post_install = POST_INSTALL.read_text(encoding="utf-8")
        self.assertIn("dnsmasq", apkbuild)
        self.assertIn("j7elte-usb-recovery.initd", apkbuild)
        self.assertIn("usb-recovery.nmconnection", apkbuild)
        self.assertIn("for service in j7elte-usb-recovery networkmanager sshd; do", post_install)
        self.assertIn('rc-update add "$service" default', post_install)
        self.assertIn("rc-update is required to enable boot services", post_install)
        self.assertIn("return 1", post_install)


if __name__ == "__main__":
    unittest.main()
