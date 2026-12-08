# SPDX-License-Identifier: MIT
"""Connects a simulated CAN controller to a Linux SocketCAN interface.

    sudo modprobe vcan
    sudo ip link add dev vcan0 type vcan && sudo ip link set up vcan0
    openc166-sim serve image.bin --board 5wy19 --can 1=vcan0 --can 2=vcan1

Frames the ECU sends appear on the interface (candump vcan0), and frames
other programs send there (cansend, isotpsend, python-can, a tester) reach
the ECU's message objects. A virtual interface has no bit timing, so the
controller's BTR only sets how long the ECU's own frames take in simulated
time. Nothing models bus errors: every frame the ECU sends is acknowledged.

The bridge also works on a real interface (can0 with a USB adapter), but
the ECU is paced to real time only roughly (in slices of a few ms), so a
physical bus sees its frames in bursts.
"""

from __future__ import annotations

import logging
import socket
import struct
from typing import Optional

from . import sim as simmod

logger = logging.getLogger(__name__)

# struct can_frame: can_id (with the flags below), DLC, 3 bytes padding, data.
_FRAME = struct.Struct("=IB3x8s")
_EFF = 0x80000000
_RTR = 0x40000000
_ERR = 0x20000000


def encode(f: simmod.CanFrame) -> bytes:
    """A frame in SocketCAN's struct can_frame layout."""
    can_id = (f.id & 0x1FFFFFFF) | _EFF if f.extended else f.id & 0x7FF
    if f.remote:
        can_id |= _RTR
    return _FRAME.pack(can_id, min(f.length, 15), f.data.ljust(8, b"\0"))


def decode(raw: bytes) -> Optional[simmod.CanFrame]:
    """A struct can_frame as a CanFrame; None for an error frame."""
    can_id, dlc, data = _FRAME.unpack(raw[: _FRAME.size])
    if can_id & _ERR:
        return None
    ext = bool(can_id & _EFF)
    ident = can_id & (0x1FFFFFFF if ext else 0x7FF)
    if can_id & _RTR:
        return simmod.CanFrame(ident, b"", extended=ext, remote=True, dlc=dlc & 0x0F)
    n = min(dlc, 8)
    return simmod.CanFrame(ident, bytes(data[:n]), extended=ext, dlc=None if dlc <= 8 else dlc & 0x0F)


def open_socket(interface: str) -> socket.socket:
    """A raw CAN socket bound to 'interface', non-blocking."""
    if not hasattr(socket, "AF_CAN"):
        raise OSError("SocketCAN needs Linux")
    sock = socket.socket(socket.AF_CAN, socket.SOCK_RAW, socket.CAN_RAW)
    try:
        sock.bind((interface,))
    except OSError as e:
        sock.close()
        raise OSError("cannot open CAN interface {}: {} (for a virtual one: sudo modprobe vcan; "
                      "sudo ip link add dev {} type vcan; sudo ip link set up {})".format(
                          interface, e.strerror or e, interface, interface)) from e
    sock.setblocking(False)
    return sock


class CanBridge:
    """Moves frames between one CAN controller and one SocketCAN socket.
    Call poll() between slices of simulated time."""

    def __init__(self, s: simmod.Simulator, interface: str, controller: int = 1,
                 sock: Optional[socket.socket] = None):
        self.s = s
        self.interface = interface
        self.controller = controller
        self.sock = sock if sock is not None else open_socket(interface)
        self.stats = {"to_ecu": 0, "from_ecu": 0, "dropped": 0}
        # What the ECU sent before anyone listened is not replayed.
        self.s.can_receive(controller)

    def close(self) -> None:
        self.sock.close()

    def poll(self) -> None:
        """Hands frames from the interface to the ECU, and the ECU's frames
        to the interface."""
        while True:
            try:
                raw = self.sock.recv(72)
            except (BlockingIOError, InterruptedError):
                break
            f = decode(raw)
            if f is None:
                continue
            logger.debug("%9.4f s  %s -> CAN%d %s", self.s.time, self.interface, self.controller, f)
            self.s.can_send(f, controller=self.controller)
            self.stats["to_ecu"] += 1
        for f in self.s.can_receive(self.controller):
            logger.debug("%9.4f s  CAN%d -> %s %s", self.s.time, self.controller, self.interface, f)
            try:
                self.sock.send(encode(f))
                self.stats["from_ecu"] += 1
            except OSError:
                # ENOBUFS: the interface queue is full. A real controller
                # would retry; the frame is dropped.
                self.stats["dropped"] += 1
