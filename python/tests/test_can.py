# SPDX-License-Identifier: MIT
"""The CAN controllers from Python, and the SocketCAN bridge."""

import os
import socket
import unittest

import openc166
from openc166 import canbridge, sim

# On a bare C167CS: object 1 receives 100H, and for each frame object 2
# sends 200H with the first data byte plus one.
ECHO = """$MOD167
$SEGMENTED
$INCLUDE(REG167.INC)
CODE0   SECTION CODE AT 0
START:  DISWDT
        OR      SYSCON, #0004H          ; XPEN: CAN1 is on after reset
        EINIT
        MOV     R1, #0EF00H
        MOV     R0, #3601H
        MOV     [R1+#4], R0             ; BTR
        MOV     R0, #0FFFFH
        MOV     [R1+#6], R0             ; GMS
        MOV     R0, #5595H
        MOV     [R1+#10H], R0           ; object 1: valid
        MOV     R0, #0020H
        MOV     [R1+#12H], R0           ; 100H
        MOV     R0, #0080H
        MOV     [R1+#16H], R0           ; receive
        MOV     R0, #5595H
        MOV     [R1+#20H], R0           ; object 2: valid
        MOV     R0, #0040H
        MOV     [R1+#22H], R0           ; 200H
        MOV     R0, #0018H
        MOV     [R1+#26H], R0           ; transmit, DLC 1
        MOV     R0, #0
        MOV     [R1], R0                ; out of INIT
WAIT:   MOV     R2, [R1+#10H]
        AND     R2, #0300H
        CMP     R2, #0200H              ; NEWDAT?
        JMPR    cc_NE, WAIT
        MOV     R0, #0FDFFH
        MOV     [R1+#10H], R0           ; NEWDAT reset
        MOVB    RL5, [R1+#17H]
        ADDB    RL5, #1
        MOVB    [R1+#27H], RL5
        MOV     R0, #0E6FFH
        MOV     [R1+#20H], R0           ; TXRQ
        JMPR    cc_UC, WAIT
CODE0   ENDS
        END
"""


def echo_sim():
    r = openc166.assemble(ECHO, file_name="echo.a66")
    assert r.ok, r.diagnostics
    s = sim.Simulator.from_result(r, board="c167cs")
    s.run_for(0.001)
    return s


class CanTest(unittest.TestCase):
    def test_send_and_receive(self):
        s = echo_sim()
        self.assertEqual(s.can_bitrate(1), 520833)  # 25 MHz
        self.assertEqual(s.can_receive(1), [])
        s.can_send(0x100, b"\x41", controller=1)
        s.can_send(0x101, b"\x99")  # no object takes it
        s.run_for(0.001)
        self.assertEqual(s.can_receive(1), [sim.CanFrame(0x200, b"\x42")])
        s.can_send(sim.CanFrame(0x100, b"\x07\x08"))
        s.run_for(0.001)
        (f,) = s.can_receive(1)
        self.assertEqual(str(f), "200#08")

    def test_send_takes_any_frame_like_object(self):
        # Under "python -m openc166.sim serve" the bridge's CanFrame is not
        # the Simulator module's CanFrame class.
        import collections

        Frame = collections.namedtuple("Frame", "id data extended remote dlc length")
        s = echo_sim()
        s.can_send(Frame(0x100, b"\x30", False, False, None, 1))
        s.run_for(0.001)
        self.assertEqual(s.can_receive(1), [sim.CanFrame(0x200, b"\x31")])

    def test_frame_text_and_errors(self):
        self.assertEqual(str(sim.CanFrame(0x7E8, bytes([2, 0x41, 0]))), "7E8#024100")
        self.assertEqual(str(sim.CanFrame(0x18DAF110, b"", extended=True, remote=True, dlc=8)), "18DAF110#R8")
        s = echo_sim()
        with self.assertRaises(ValueError):
            s.can_send(0x100, bytes(9))
        with self.assertRaises(sim.SimulatorError):
            s.can_send(0x100, b"", controller=3)

    def test_socketcan_frame_layout(self):
        f = sim.CanFrame(0x18DAF110, b"\x01\x02", extended=True)
        raw = canbridge.encode(f)
        self.assertEqual(len(raw), 16)
        self.assertEqual(raw[:5], bytes.fromhex("10F1DA98") + b"\x02")
        self.assertEqual(canbridge.decode(raw), f)
        rtr = sim.CanFrame(0x123, b"", remote=True, dlc=4)
        self.assertEqual(canbridge.decode(canbridge.encode(rtr)), rtr)
        self.assertIsNone(canbridge.decode(canbridge.encode(sim.CanFrame(0x1, b"")) [:3] + b"\x20" + bytes(12)))

    def test_bridge_moves_frames_both_ways(self):
        # Datagram sockets keep frame boundaries as a CAN socket does. UDP on
        # the loopback, not AF_UNIX, which Windows lacks.
        ours = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        peer = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        ours.bind(("127.0.0.1", 0))
        peer.bind(("127.0.0.1", 0))
        ours.connect(peer.getsockname())
        peer.connect(ours.getsockname())
        ours.setblocking(False)
        s = echo_sim()
        b = canbridge.CanBridge(s, "test", controller=1, sock=ours)
        try:
            peer.send(canbridge.encode(sim.CanFrame(0x100, b"\x10")))
            for _ in range(3):
                b.poll()
                s.run_for(0.001)
            b.poll()
            peer.settimeout(1)
            self.assertEqual(canbridge.decode(peer.recv(72)), sim.CanFrame(0x200, b"\x11"))
            self.assertEqual(b.stats, {"to_ecu": 1, "from_ecu": 1, "dropped": 0})
        finally:
            b.close()
            peer.close()


@unittest.skipUnless(os.path.exists("/sys/class/net/vcan0"), "needs a vcan0 interface")
class VcanTest(unittest.TestCase):
    def test_echo_over_vcan0(self):
        s = echo_sim()
        b = canbridge.CanBridge(s, "vcan0", controller=1)
        tester = canbridge.open_socket("vcan0")
        try:
            tester.send(canbridge.encode(sim.CanFrame(0x100, b"\x20")))
            got = None
            for _ in range(50):
                b.poll()
                s.run_for(0.001)
                b.poll()
                try:
                    got = canbridge.decode(tester.recv(72))
                    break
                except BlockingIOError:
                    pass
            self.assertEqual(got, sim.CanFrame(0x200, b"\x21"))
        finally:
            tester.close()
            b.close()


if __name__ == "__main__":
    unittest.main()
