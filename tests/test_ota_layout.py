from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]


class OtaLayoutTests(unittest.TestCase):
    def test_tls_validation_and_ota_rollback_enabled(self):
        defaults = (ROOT / "sdkconfig.defaults").read_text().splitlines()
        for setting in (
            "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y",
            "CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=y",
            "CONFIG_MBEDTLS_HAVE_TIME_DATE=y",
        ):
            self.assertIn(setting, defaults)

    def test_two_aligned_slots_and_unchanged_storage(self):
        rows = {}
        for line in (ROOT / "partitions.csv").read_text().splitlines():
            if not line.strip() or line.lstrip().startswith("#"):
                continue
            name, kind, subtype, offset, length = [v.strip() for v in line.split(",")][:5]
            rows[name] = (kind, subtype, int(offset, 0), int(length, 0))
        self.assertEqual(rows["storage"], ("data", "fat", 0x380000, 0xC80000))
        self.assertEqual(rows["nvs"], ("data", "nvs", 0xA000, 0x6000))
        self.assertEqual(rows["phy_init"], ("data", "phy", 0x10000, 0x1000))
        self.assertEqual(rows["otadata"], ("data", "ota", 0x11000, 0x2000))
        self.assertEqual(rows["ota_0"], ("app", "ota_0", 0x20000, 0x1B0000))
        self.assertEqual(rows["ota_1"], ("app", "ota_1", 0x1D0000, 0x1B0000))
        prior_end = 0x9000
        for kind, _, offset, length in sorted(rows.values(), key=lambda x: x[2]):
            self.assertGreaterEqual(offset, prior_end)
            if kind == "app":
                self.assertEqual(offset % 0x10000, 0)
            prior_end = offset + length
        self.assertLessEqual(prior_end, 16 * 1024 * 1024)


if __name__ == "__main__":
    unittest.main()
