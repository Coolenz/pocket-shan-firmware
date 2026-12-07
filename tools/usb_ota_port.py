"""Follow the selected USB Serial/JTAG endpoint across COM renumbering."""

from dataclasses import dataclass
import re
from typing import Optional

from serial.tools import list_ports


NATIVE_USB_SERIAL_JTAG = (0x303A, 0x1001)


class PortLocationError(OSError):
    """The serial device cannot currently be located without guessing."""


def _port_key(port):
    name = (port[4:] if port.startswith("\\\\.\\") else port).upper()
    if name.startswith("COM") and name[3:].isdigit():
        return name
    return port


def _serial_number(port):
    value = (port.serial_number or "").strip().casefold()
    # PySerial can fall back to a Windows-generated PnP instance ID.
    if value in ("", "n/a", "none", "unknown") or "&" in value or "\\" in value:
        return None
    return value


def _usb_location(port):
    value = (port.location or "").strip().casefold()
    # Require at least one hub port after the bus number. A bare interface is not a location.
    return value if re.fullmatch(r"\d+-\d+(?:\.\d+)*(?::[\w.]+)?", value) else None


@dataclass(frozen=True)
class _PortMetadata:
    vid: Optional[int]
    pid: Optional[int]
    serial: Optional[str]
    location: Optional[str]

    @classmethod
    def read(cls, port):
        return cls(port.vid, port.pid, _serial_number(port), _usb_location(port))

    @property
    def native(self):
        return (self.vid, self.pid) == NATIVE_USB_SERIAL_JTAG

    @property
    def identified(self):
        return self.native and (self.serial is not None or self.location is not None)

    def conflicts_with(self, current):
        usb_id_changed = any(
            before is not None and after is not None and before != after
            for before, after in ((self.vid, current.vid), (self.pid, current.pid))
        )
        if usb_id_changed:
            return True
        if self.serial is not None and current.serial is not None:
            return self.serial != current.serial
        return self.location is not None and current.location is not None and self.location != current.location


def list_native_ports() -> list[str]:
    """List native USB Serial/JTAG port names reported by the operating system."""
    return sorted({port.device for port in list_ports.comports()
                   if (port.vid, port.pid) == NATIVE_USB_SERIAL_JTAG})


class OtaPort:
    """Pin one endpoint selected by its explicit port name."""

    def __init__(self, port):
        self.original_port = port
        try:
            ports = list_ports.comports()
        except OSError:
            ports = []
        original = self._explicit_port(ports)
        self._metadata = _PortMetadata.read(original) if original is not None else None

    @property
    def has_usb_identity(self):
        metadata = self._metadata
        return metadata is not None and metadata.identified

    @property
    def has_usb_serial(self):
        return self.usb_serial is not None

    @property
    def usb_serial(self):
        metadata = self._metadata
        return metadata.serial if metadata is not None and metadata.native else None

    def _explicit_port(self, ports):
        name = _port_key(self.original_port)
        matches = [port for port in ports if _port_key(port.device) == name]
        if len(matches) > 1:
            raise PortLocationError(f"{self.original_port} 的串口枚举结果不唯一")
        return matches[0] if matches else None

    def resolve(self):
        try:
            ports = list_ports.comports()
        except OSError as error:
            if self._metadata is None:
                return self.original_port
            raise PortLocationError(f"无法重新枚举 {self.original_port} 的 USB 串口") from error

        if not self.has_usb_identity:
            original = self._explicit_port(ports)
            if original is None:
                return self.original_port
            metadata = _PortMetadata.read(original)
            if self._metadata is None and metadata.identified:
                # The explicit endpoint was unavailable on the first scan.
                self._metadata = metadata
            else:
                if self._metadata is not None and self._metadata.conflicts_with(metadata):
                    raise PortLocationError(f"{self.original_port} 已被另一台设备占用")
                return self.original_port

        identity = self._metadata
        matches = []
        for port in ports:
            current = _PortMetadata.read(port)
            if not current.native:
                continue
            if identity.serial is not None:
                same = identity.serial == current.serial
            else:
                same = identity.location == current.location
            if same:
                matches.append(port.device)
        if len(matches) == 1:
            return matches[0]
        if matches:
            raise PortLocationError(f"{self.original_port} 对应的 USB 设备标识不唯一")
        if self._explicit_port(ports) is not None:
            raise PortLocationError(f"{self.original_port} 上的设备标识已变化或不可读取")
        raise PortLocationError(f"等待 {self.original_port} 对应的 USB 设备重新枚举")
