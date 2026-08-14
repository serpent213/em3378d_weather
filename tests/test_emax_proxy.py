import unittest

from tools.emax_proxy import cloud_rx_command, packet_summary, parse_firmware_line


class FirmwareLineTest(unittest.TestCase):
    def test_cloud_frame(self):
        parsed = parse_firmware_line("@CLOUD_TX 123 aa3c5701009569ea21ba0101")
        self.assertEqual(parsed["event"], "cloud_tx")
        self.assertEqual(parsed["device_us"], 123)
        self.assertEqual(parsed["data"], bytes.fromhex("aa3c5701009569ea21ba0101"))

    def test_text_event(self):
        self.assertEqual(
            parse_firmware_line("@STATE 456 DATA"),
            {"event": "state", "device_us": 456, "text": "DATA"},
        )

    def test_non_protocol_output_is_retained(self):
        self.assertEqual(
            parse_firmware_line("boot noise"),
            {"event": "serial_noise", "text": "boot noise"},
        )

    def test_malformed_hex_is_not_forwardable(self):
        parsed = parse_firmware_line("@CLOUD_TX 123 not-hex")
        self.assertEqual(parsed["event"], "malformed_firmware_line")
        self.assertNotIn("data", parsed)


class TransportFormatTest(unittest.TestCase):
    def test_cloud_rx_command(self):
        self.assertEqual(cloud_rx_command(b"\xaa\x3c\x00"), b"@CLOUD_RX aa3c00\n")

    def test_packet_summary(self):
        frame = bytes.fromhex("aa3c5701009569ea21ba5230")
        self.assertEqual(packet_summary(frame), "52/30 12B")


if __name__ == "__main__":
    unittest.main()
