from types import SimpleNamespace
import unittest
from unittest.mock import patch

from tools.usb_ota_port import NATIVE_USB_SERIAL_JTAG, OtaPort, PortLocationError, list_native_ports


def usb_port(name, serial=None, location=None, usb_id=NATIVE_USB_SERIAL_JTAG):
    vid, pid = usb_id
    return SimpleNamespace(device=name, serial_number=serial, location=location, vid=vid, pid=pid)


class OtaPortTest(unittest.TestCase):
    def setUp(self):
        enumerator = patch("tools.usb_ota_port.list_ports.comports")
        self.addCleanup(enumerator.stop)
        self.comports = enumerator.start()

    def test_native_port_list_omits_usb_bridges_and_ignores_duplicate_names(self):
        self.comports.return_value = [
            usb_port("COM8", "first-board"),
            usb_port("COM2", "bridge", usb_id=(0x10C4, 0xEA60)),
            usb_port("COM9", "second-board"),
            usb_port("COM1", usb_id=(None, None)),
            usb_port("COM8", "first-board"),
        ]
        self.assertEqual(list_native_ports(), ["COM8", "COM9"])

    def test_original_name_and_usb_serial_are_matched_case_insensitively(self):
        self.comports.return_value = [usb_port("COM9", "7C:DF:A1:A2:8F:38", "1-2:x.0")]
        port = OtaPort("\\\\.\\com9")
        self.assertTrue(port.has_usb_identity)
        self.assertEqual(port.resolve(), "COM9")
        self.comports.return_value = [
            usb_port("COM9", "another-board", "1-2:x.0"),
            usb_port("COM11", "7c:df:a1:a2:8f:38", "1-5.3:x.0"),
            usb_port("COM12", "7c:df:a1:a2:8f:38", "1-3:x.0", usb_id=(0x303A, 0x1002)),
        ]
        self.assertEqual(port.resolve(), "COM11")

    def test_waits_for_the_pinned_board_to_return_and_refuses_reused_port(self):
        self.comports.return_value = [usb_port("COM9", "board-a")]
        port = OtaPort("COM9")
        self.comports.return_value = []
        with self.assertRaises(PortLocationError):
            port.resolve()
        self.comports.return_value = [usb_port("COM9", "board-b")]
        with self.assertRaises(PortLocationError):
            port.resolve()
        self.comports.return_value = [usb_port("COM28", "board-a")]
        self.assertEqual(port.resolve(), "COM28")

    def test_duplicate_serials_raise_even_when_one_is_still_on_the_original_port(self):
        self.comports.return_value = [usb_port("COM9", "board-a", "1-2:x.0")]
        port = OtaPort("COM9")
        self.comports.return_value = [
            usb_port("COM9", "board-a", "1-2:x.0"),
            usb_port("COM11", "board-a", "1-7:x.0"),
        ]
        with self.assertRaises(PortLocationError):
            port.resolve()

    def test_missing_serial_does_not_use_a_pinned_serials_old_location(self):
        self.comports.return_value = [usb_port("COM9", "board-a", "1-2:x.0")]
        port = OtaPort("COM9")
        self.comports.return_value = [usb_port("COM11", None, "1-2:x.0")]
        with self.assertRaises(PortLocationError):
            port.resolve()

    def test_windows_pnp_instance_ids_can_fall_back_to_exact_usb_location(self):
        self.comports.return_value = [usb_port("COM9", "7&11B51&0&0000", "1-2.3:x.0")]
        port = OtaPort("COM9")
        self.assertTrue(port.has_usb_identity)
        self.comports.return_value = [
            usb_port("COM10", "8&903&0&0000", "1-2.3:x.1"),
            usb_port("COM14", "8&123&0&0000", "1-2.3:x.0"),
        ]
        self.assertEqual(port.resolve(), "COM14")
        self.comports.return_value.append(usb_port("COM27", None, "1-2.3:x.0"))
        with self.assertRaises(PortLocationError):
            port.resolve()

    def test_absent_original_port_can_be_pinned_when_it_first_appears(self):
        self.comports.return_value = []
        port = OtaPort("COM9")
        self.assertFalse(port.has_usb_identity)
        self.comports.return_value = [usb_port("COM11", "board-a", "1-2:x.0")]
        self.assertEqual(port.resolve(), "COM9")
        self.assertFalse(port.has_usb_identity)
        self.comports.return_value = [usb_port("COM9", "board-a", "1-2:x.0")]
        self.assertEqual(port.resolve(), "COM9")
        self.assertTrue(port.has_usb_identity)
        self.comports.return_value = [usb_port("COM11", "board-a", "1-2:x.0")]
        self.assertEqual(port.resolve(), "COM11")

    def test_late_match_with_duplicate_serial_is_not_arbitrarily_selected(self):
        self.comports.return_value = []
        port = OtaPort("COM9")
        self.comports.return_value = [
            usb_port("COM9", "board-a", "1-2:x.0"),
            usb_port("COM11", "board-a", "1-5:x.0"),
        ]
        with self.assertRaises(PortLocationError):
            port.resolve()

    def test_present_unidentified_port_does_not_later_adopt_the_occupant(self):
        self.comports.return_value = [usb_port("COM9", usb_id=(None, None))]
        port = OtaPort("COM9")
        self.comports.return_value = [usb_port("COM9", "board-a", "1-2:x.0")]
        self.assertEqual(port.resolve(), "COM9")
        self.assertFalse(port.has_usb_identity)
        self.comports.return_value = [usb_port("COM11", "board-a", "1-2:x.0")]
        self.assertEqual(port.resolve(), "COM9")

    def test_interface_number_without_hub_path_is_not_a_location(self):
        self.comports.return_value = [usb_port("COM9", None, ":x.0")]
        port = OtaPort("COM9")
        self.assertFalse(port.has_usb_identity)
        self.comports.return_value = [usb_port("COM11", None, ":x.0")]
        self.assertEqual(port.resolve(), "COM9")

    def test_non_native_usb_has_no_automatic_follow_and_rejects_known_replacement(self):
        self.comports.return_value = [usb_port("COM9", "bridge-a", "1-2", usb_id=(0x10C4, 0xEA60))]
        port = OtaPort("COM9")
        self.assertFalse(port.has_usb_identity)
        self.comports.return_value = [usb_port("COM11", "bridge-a", "1-2", usb_id=(0x10C4, 0xEA60))]
        self.assertEqual(port.resolve(), "COM9")
        self.comports.return_value = [usb_port("COM9", "board-a", "1-2")]
        with self.assertRaises(PortLocationError):
            port.resolve()

    def test_initial_enumeration_failure_keeps_explicit_port_only(self):
        self.comports.side_effect = OSError("enumeration unavailable")
        port = OtaPort("COM9")
        self.assertFalse(port.has_usb_identity)
        self.assertEqual(port.resolve(), "COM9")

    def test_enumeration_failure_after_pinning_never_reopens_original_blindly(self):
        self.comports.return_value = [usb_port("COM9", "board-a")]
        port = OtaPort("COM9")
        self.comports.side_effect = OSError("enumeration unavailable")
        with self.assertRaises(PortLocationError):
            port.resolve()


if __name__ == "__main__":
    unittest.main()
