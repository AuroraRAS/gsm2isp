#!/usr/bin/env python3
"""
End-to-end integration tests for gsm2sip:
  1. Real ModemManager (mmcli -m 0, no SIM) + ClearChat Pro USB + live SIP UDP.
  2. Auto-fallback (MM -> PTY AT serial simulator) + ClearChat Pro USB + real SIP/RTP:
     - SIP -> GSM outgoing call, 180/183, 200 OK, bidirectional RTP PCMU, DTMF, BYE
     - GSM -> SIP incoming call, caller ID, ATA, bidirectional RTP PCMU, NO CARRIER -> BYE
     - SIP -> GSM outgoing UTF-8/UCS2 SMS
     - GSM -> SIP incoming UTF-8/UCS2 SMS (+CMT and +CMTI/AT+CMGR)
"""

import argparse
from calendar import timegm
import errno
import fcntl
import hashlib
import math
import os
from pathlib import Path
import pty
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import termios
import threading
import time
import tty
import wave


def to_ucs2_hex(s: str) -> str:
    return s.encode("utf-16-be").hex().upper()


def from_ucs2_hex(h: str) -> str:
    return bytes.fromhex(h).decode("utf-16-be")


def sms_deliver_pdu(sender, text, concat=None, ucs2=False):
    digits = sender.removeprefix("+")
    bcd = "".join(pair[::-1] for pair in re.findall("..", digits + "F" * (len(digits) % 2)))
    udh = b""
    if concat:
        ref, total, seq, wide = concat
        if wide:
            udh = bytes((6, 0x08, 4, ref >> 8, ref & 0xFF, total, seq))
        else:
            udh = bytes((5, 0x00, 3, ref, total, seq))

    if ucs2:
        data = udh + text.encode("utf-16-be")
        udl = len(data)
    else:
        septets = []
        extensions = {"^": 0x14, "€": 0x65}
        for ch in text:
            if ch in extensions:
                septets.extend((0x1B, extensions[ch]))
            else:
                septets.append(0 if ch == "@" else ord(ch))
        header_septets = (len(udh) * 8 + 6) // 7
        packed = int.from_bytes(udh, "little")
        for i, septet in enumerate(septets, header_septets):
            packed |= septet << (i * 7)
        udl = header_septets + len(septets)
        data = packed.to_bytes((udl * 7 + 7) // 8, "little")

    assert len(data) <= 140
    # Include an SMSC address to exercise the distinction between TPDU and PDU lengths.
    return (bytes.fromhex("03912143") + bytes((0x40 if udh else 0, len(digits), 0x91))
            + bytes.fromhex(bcd) + bytes((0, 8 if ucs2 else 0))
            + bytes.fromhex("62216000210000") + bytes((udl,)) + data)


def sip_host(ip: str) -> str:
    return f"[{ip}]" if ":" in ip else ip


def ulaw_to_s16(payload: bytes) -> list[int]:
    """Decode ITU-T G.711 mu-law bytes to signed 16-bit PCM samples."""
    samples = []
    for b in payload:
        u = (~b) & 0xFF
        sign = u & 0x80
        exponent = (u >> 4) & 0x07
        mantissa = u & 0x0F
        magnitude = ((mantissa << 3) + 0x84) << exponent
        magnitude -= 0x84
        samples.append(-magnitude if sign else magnitude)
    return samples


def drain_rtp(sock: socket.socket):
    sock.setblocking(False)
    while True:
        try:
            sock.recvfrom(4096)
        except BlockingIOError:
            break


def collect_pcmu_samples(sock: socket.socket, duration: float) -> tuple[int, list[int]]:
    """Receive RTP PT=0 (PCMU) packets for `duration` seconds."""
    sock.setblocking(False)
    pkt_count = 0
    samples = []
    deadline = time.monotonic() + duration
    while time.monotonic() < deadline:
        try:
            pkt, _ = sock.recvfrom(2048)
        except BlockingIOError:
            time.sleep(0.01)
            continue
        if len(pkt) < 12 or (pkt[0] >> 6) != 2:
            continue
        pt = pkt[1] & 0x7F
        if pt != 0:
            continue
        cc = pkt[0] & 0x0F
        hdr_len = 12 + cc * 4
        if pkt[0] & 0x10:
            if len(pkt) < hdr_len + 4:
                continue
            ext_words = struct.unpack(">H", pkt[hdr_len + 2:hdr_len + 4])[0]
            hdr_len += 4 + ext_words * 4
        if hdr_len >= len(pkt):
            continue
        pkt_count += 1
        samples.extend(ulaw_to_s16(pkt[hdr_len:]))
    return pkt_count, samples


def pcm_stats(samples: list[int]) -> tuple[int, float]:
    if not samples:
        return 0, 0.0
    peak = max(abs(s) for s in samples)
    rms = math.sqrt(sum(s * s for s in samples) / len(samples))
    return peak, rms


def find_free_udp_port(ip="127.0.0.1") -> int:
    family = socket.AF_INET6 if ":" in ip else socket.AF_INET
    with socket.socket(family, socket.SOCK_DGRAM) as s:
        s.bind((ip, 0))
        return s.getsockname()[1]


class MiniSipEndpoint:
    """Minimal SIP/SDP/RTP test endpoint over IPv4 or IPv6 UDP."""

    def __init__(self, port: int, ip="127.0.0.1"):
        self.ip = ip
        self.host = sip_host(ip)
        family = socket.AF_INET6 if ":" in ip else socket.AF_INET
        self.sdp_family = "IP6" if family == socket.AF_INET6 else "IP4"
        self.sock = socket.socket(family, socket.SOCK_DGRAM)
        self.sock.bind((self.ip, port))
        self.port = self.sock.getsockname()[1]
        self.sock.settimeout(0.2)

        self.rtp_sock = socket.socket(family, socket.SOCK_DGRAM)
        self.rtp_sock.bind((self.ip, 0))
        self.rtp_port = self.rtp_sock.getsockname()[1]
        self.rtp_sock.settimeout(0.1)

        self.running = True
        self.messages = []
        self.lock = threading.Lock()
        self.cond = threading.Condition(self.lock)

        # UAS auto-responder hooks
        self.auto_answer_invite = False
        self.manual_invite_answer = False
        self.auto_reply_sms = True
        self.received_invites = []
        self.received_sip_messages = []
        self.received_byes = []
        self.last_dialog = {}

        self.rx_thread = threading.Thread(target=self._rx_loop, daemon=True)
        self.rx_thread.start()

    def close(self):
        self.running = False
        try:
            self.rx_thread.join(timeout=1.0)
        except Exception:
            pass
        self.sock.close()
        self.rtp_sock.close()

    def _rx_loop(self):
        while self.running:
            try:
                data, addr = self.sock.recvfrom(8192)
            except socket.timeout:
                continue
            except OSError:
                break

            text = data.decode("utf-8", errors="replace")
            if not text.strip():
                continue
            head, _, body = text.partition("\r\n\r\n")
            lines = head.split("\r\n")
            first = lines[0]
            hdrs = {}
            via_list = []
            for ln in lines[1:]:
                if ":" in ln:
                    k, v = ln.split(":", 1)
                    kl = k.strip().lower()
                    vs = v.strip()
                    if kl == "via":
                        via_list.append(vs)
                    hdrs[kl] = vs

            pkt = {
                "first": first,
                "headers": hdrs,
                "vias": via_list,
                "body": body,
                "raw": text,
                "addr": addr,
            }

            if not first.startswith("SIP/2.0 "):
                # Incoming SIP request
                method = first.split(" ", 1)[0]
                if method == "INVITE":
                    self.received_invites.append(pkt)
                    self._handle_incoming_invite(pkt)
                elif method == "MESSAGE":
                    self.received_sip_messages.append(pkt)
                    if self.auto_reply_sms:
                        self._send_reply(pkt, 200, "OK")
                elif method == "BYE":
                    self.received_byes.append(pkt)
                    self._send_reply(pkt, 200, "OK")
                elif method == "ACK":
                    pass
                elif method == "OPTIONS":
                    self._send_reply(pkt, 200, "OK")

            with self.cond:
                self.messages.append(pkt)
                self.cond.notify_all()

    def _send_reply(self, req_pkt, code: int, reason: str, body: str = "",
                    extra_hdrs: str = "", contact=None):
        hdrs = req_pkt["headers"]
        vias = "\r\n".join(f"Via: {v}" for v in req_pkt["vias"])
        to_val = hdrs.get("to", "")
        if "tag=" not in to_val.lower():
            to_val = f"{to_val};tag=uas123"
        if contact is None:
            contact = f"<sip:uas@{self.host}:{self.port};transport=udp>"
        resp = (
            f"SIP/2.0 {code} {reason}\r\n"
            f"{vias}\r\n"
            f"From: {hdrs.get('from', '')}\r\n"
            f"To: {to_val}\r\n"
            f"Call-ID: {hdrs.get('call-id', '')}\r\n"
            f"CSeq: {hdrs.get('cseq', '')}\r\n"
            f"Contact: {contact}\r\n"
            f"{extra_hdrs}"
            f"Content-Length: {len(body.encode('utf-8'))}\r\n"
            f"\r\n{body}"
        )
        self.sock.sendto(resp.encode("utf-8"), req_pkt["addr"])

    def _handle_incoming_invite(self, req_pkt):
        if self.manual_invite_answer:
            return
        if not self.auto_answer_invite:
            self._send_reply(req_pkt, 486, "Busy Here")
            return

        self._send_reply(req_pkt, 180, "Ringing")
        time.sleep(0.05)

        sdp = (
            "v=0\r\n"
            f"o=uas 1234 1234 IN {self.sdp_family} {self.ip}\r\n"
            "s=test\r\n"
            f"c=IN {self.sdp_family} {self.ip}\r\n"
            "t=0 0\r\n"
            f"m=audio {self.rtp_port} RTP/AVP 0 101\r\n"
            "a=rtpmap:0 PCMU/8000\r\n"
            "a=rtpmap:101 telephone-event/8000\r\n"
            "a=fmtp:101 0-15\r\n"
            "a=sendrecv\r\n"
        )
        self._send_reply(
            req_pkt, 200, "OK", body=sdp,
            extra_hdrs="Content-Type: application/sdp\r\n"
        )
        # Parse remote RTP port
        m = re.search(r"m=audio\s+(\d+)\s+RTP", req_pkt["body"])
        if m:
            self.last_dialog["remote_rtp"] = (self.ip, int(m.group(1)))

    def wait_for(self, predicate, timeout=8.0):
        deadline = time.time() + timeout
        with self.cond:
            while True:
                for i, pkt in enumerate(self.messages):
                    if predicate(pkt):
                        return self.messages.pop(i)
                rem = deadline - time.time()
                if rem <= 0:
                    raise TimeoutError("Timed out waiting for SIP packet")
                self.cond.wait(rem)

    def clear_messages(self):
        with self.lock:
            self.messages.clear()

    def send_raw(self, text: str, target_port: int):
        self.sock.sendto(text.encode("utf-8"), (self.ip, target_port))

    def send_message(self, target_port: int, user: str, body: str, extra_hdrs: str = "") -> dict:
        self.clear_messages()
        cid = f"msg-{time.time_ns()}@{self.ip}"
        bbytes = body.encode("utf-8")
        req = (
            f"MESSAGE sip:{user}@{self.host}:{target_port} SIP/2.0\r\n"
            f"Via: SIP/2.0/UDP {self.host}:{self.port};branch=z9hG4bK-{time.time_ns()};rport\r\n"
            f"Max-Forwards: 70\r\n"
            f"From: <sip:uac@{self.host}:{self.port}>;tag=uac1\r\n"
            f"To: <sip:{user}@{self.host}:{target_port}>\r\n"
            f"Call-ID: {cid}\r\n"
            f"CSeq: 1 MESSAGE\r\n"
            f"{extra_hdrs}"
            f"Content-Type: text/plain; charset=UTF-8\r\n"
            f"Content-Length: {len(bbytes)}\r\n"
            f"\r\n{body}"
        )
        self.send_raw(req, target_port)
        return self.wait_for(
            lambda p: p["first"].startswith("SIP/2.0 ") and p["headers"].get("call-id") == cid
        )

    def send_register(self, target_port, username, contact, call_id, cseq, authorization="",
                      server_ip=None):
        server_ip = server_ip or self.ip
        server = f"{sip_host(server_ip)}:{target_port}"
        request = (
            f"REGISTER sip:{server} SIP/2.0\r\n"
            f"Via: SIP/2.0/UDP {self.host}:{self.port};branch=z9hG4bK-{time.time_ns()};rport\r\n"
            f"Max-Forwards: 70\r\n"
            f"From: <sip:{username}@{server}>;tag=registration\r\n"
            f"To: <sip:{username}@{server}>\r\n"
            f"Call-ID: {call_id}\r\n"
            f"CSeq: {cseq} REGISTER\r\n"
            f"{contact}{authorization}"
            "Content-Length: 0\r\n\r\n"
        )
        self.sock.sendto(request.encode("utf-8"), (server_ip, target_port))
        return self.wait_for(
            lambda p: p["first"].startswith("SIP/2.0 ")
            and p["headers"].get("call-id") == call_id
            and p["headers"].get("cseq") == f"{cseq} REGISTER"
        )

    def send_invite(self, target_port: int, user: str, cseq: int = 1, to_user=None):
        self.clear_messages()
        cid = f"inv-{time.time_ns()}@{self.ip}"
        sdp = (
            "v=0\r\n"
            f"o=uac 999 999 IN {self.sdp_family} {self.ip}\r\n"
            "s=test\r\n"
            f"c=IN {self.sdp_family} {self.ip}\r\n"
            "t=0 0\r\n"
            f"m=audio {self.rtp_port} RTP/AVP 0 101\r\n"
            "a=rtpmap:0 PCMU/8000\r\n"
            "a=rtpmap:101 telephone-event/8000\r\n"
            "a=fmtp:101 0-15\r\n"
            "a=sendrecv\r\n"
        )
        req = (
            f"INVITE sip:{user}@{self.host}:{target_port} SIP/2.0\r\n"
            f"Via: SIP/2.0/UDP {self.host}:{self.port};branch=z9hG4bK-{time.time_ns()};rport\r\n"
            f"Max-Forwards: 70\r\n"
            f"From: <sip:uac@{self.host}:{self.port}>;tag=uacinv1\r\n"
            f"To: <sip:{to_user or user}@{self.host}:{target_port}>\r\n"
            f"Call-ID: {cid}\r\n"
            f"CSeq: {cseq} INVITE\r\n"
            f"Contact: <sip:uac@{self.host}:{self.port};transport=udp>\r\n"
            f"Content-Type: application/sdp\r\n"
            f"Content-Length: {len(sdp)}\r\n"
            f"\r\n{sdp}"
        )
        self.send_raw(req, target_port)
        return cid

    def send_ack(self, target_port: int, resp_pkt: dict, user: str):
        hdrs = resp_pkt["headers"]
        cseq_num = hdrs.get("cseq", "1 INVITE").split()[0]
        contact = hdrs.get("contact", f"<sip:{user}@{self.host}:{target_port}>")
        m = re.search(r"<([^>]+)>", contact)
        ruri = m.group(1) if m else f"sip:{user}@{self.host}:{target_port}"
        ack = (
            f"ACK {ruri} SIP/2.0\r\n"
            f"Via: SIP/2.0/UDP {self.host}:{self.port};branch=z9hG4bK-ack-{time.time_ns()};rport\r\n"
            f"Max-Forwards: 70\r\n"
            f"From: {hdrs.get('from', '')}\r\n"
            f"To: {hdrs.get('to', '')}\r\n"
            f"Call-ID: {hdrs.get('call-id', '')}\r\n"
            f"CSeq: {cseq_num} ACK\r\n"
            f"Content-Length: 0\r\n\r\n"
        )
        self.send_raw(ack, target_port)

    def send_bye(self, target_port: int, resp_pkt: dict, user: str):
        hdrs = resp_pkt["headers"]
        cid = hdrs.get("call-id", "")
        contact = hdrs.get("contact", f"<sip:{user}@{self.host}:{target_port}>")
        m = re.search(r"<([^>]+)>", contact)
        ruri = m.group(1) if m else f"sip:{user}@{self.host}:{target_port}"
        bye = (
            f"BYE {ruri} SIP/2.0\r\n"
            f"Via: SIP/2.0/UDP {self.host}:{self.port};branch=z9hG4bK-bye-{time.time_ns()};rport\r\n"
            f"Max-Forwards: 70\r\n"
            f"From: {hdrs.get('from', '')}\r\n"
            f"To: {hdrs.get('to', '')}\r\n"
            f"Call-ID: {cid}\r\n"
            f"CSeq: 2 BYE\r\n"
            f"Content-Length: 0\r\n\r\n"
        )
        self.send_raw(bye, target_port)
        return self.wait_for(
            lambda p: p["first"].startswith("SIP/2.0 ") and
                      p["headers"].get("call-id") == cid and
                      "BYE" in p["headers"].get("cseq", "")
        )


class AtModemSimulator:
    """PTY-backed AT modem simulator implementing 3GPP TS 27.007 voice & SMS."""

    def __init__(self, supports_pdu=False):
        self.master_fd, self.slave_fd = pty.openpty()
        tty.setraw(self.master_fd)
        tty.setraw(self.slave_fd)
        self.slave_path = os.ttyname(self.slave_fd)

        self.running = True
        self.lock = threading.Lock()
        self.commands = []
        self.cond = threading.Condition(self.lock)

        self.call_state = None  # None, 2(dial), 3(ringing), 0(active), 4(ring-in)
        self.call_dir = 0
        self.call_num = ""
        self.next_dial_response = "OK"
        self.hangup_response = "OK"
        self.creg_resp = "+CREG: 0,1"
        self.cereg_resp = "+CEREG: 0,1"
        self.cpin_responses = None
        self.clcc_override = None
        self.csmp_dcs = 0
        self.reject_csmp_values = set()
        self.require_ucs2_csmp = False
        self.cmgs_require_ascii_addr = False
        self.cmgs_force_error = None
        self.cmgs_prompt = b"> "
        self.waiting_cmgs_body = False
        self.cmgs_dest = ""
        self.supports_pdu = supports_pdu
        self.sms_mode = 1
        self.stored_sms = {}

        self.thread = threading.Thread(target=self._io_loop, daemon=True)
        self.thread.start()

    def close(self):
        self.running = False
        try:
            self.thread.join(timeout=1.0)
        except Exception:
            pass
        for fd in (self.master_fd, self.slave_fd):
            try:
                os.close(fd)
            except OSError:
                pass

    def write_urc(self, text: str):
        os.write(self.master_fd, (text + "\r\n").encode("utf-8"))

    def write_sms_pdu(self, pdu):
        assert self.sms_mode == 0
        self._reply([f"+CMT: ,{len(pdu) - 1 - pdu[0]}", pdu.hex().upper()])

    def wait_cmd(self, prefix: str, timeout=8.0) -> str:
        deadline = time.time() + timeout
        with self.cond:
            while True:
                for cmd in self.commands:
                    if cmd.startswith(prefix):
                        return cmd
                rem = deadline - time.time()
                if rem <= 0:
                    raise TimeoutError(f"Timed out waiting for AT command '{prefix}' (got {self.commands})")
                self.cond.wait(rem)

    def _reply(self, lines):
        payload = "\r\n".join(lines) + "\r\n"
        os.write(self.master_fd, payload.encode("utf-8"))

    def _io_loop(self):
        buf = bytearray()
        while self.running:
            r, _, _ = select.select([self.master_fd], [], [], 0.1)
            if not r:
                continue
            try:
                chunk = os.read(self.master_fd, 1024)
            except OSError:
                break
            if not chunk:
                break

            for b in chunk:
                if self.waiting_cmgs_body:
                    if b == 0x1A:
                        body_txt = buf.decode("utf-8", errors="replace")
                        buf.clear()
                        self.waiting_cmgs_body = False
                        with self.cond:
                            self.commands.append(f"CMGS_BODY:{self.cmgs_dest}:{body_txt}")
                            self.cond.notify_all()
                        self._reply(["+CMGS: 42", "OK"])
                    elif b == 0x1B:
                        buf.clear()
                        self.waiting_cmgs_body = False
                        self._reply(["OK"])
                    else:
                        buf.append(b)
                    continue

                if b in (13, 10):
                    if buf:
                        cmd = buf.decode("utf-8", errors="replace").strip()
                        buf.clear()
                        if cmd:
                            self._handle_at(cmd)
                else:
                    buf.append(b)

    def _handle_at(self, cmd: str):
        with self.cond:
            self.commands.append(cmd)
            self.cond.notify_all()

        if cmd == "AT" or cmd == "ATE0" or cmd.startswith("AT+CMEE=") or \
           cmd.startswith("AT+CLIP=") or cmd.startswith("AT+CRC=") or \
           cmd.startswith("AT+CNMI="):
            self._reply(["OK"])
        elif cmd.startswith("AT+CMGF="):
            mode = int(cmd.split("=", 1)[1])
            if mode == 0 and not self.supports_pdu:
                self._reply(["ERROR"])
            else:
                self.sms_mode = mode
                self._reply(["OK"])
        elif cmd == "AT+CSCS=?":
            self._reply(['+CSCS: ("GSM","UCS2","IRA")', "OK"])
        elif cmd.startswith("AT+CSCS="):
            self._reply(["OK"])
        elif cmd == "AT+CGMI":
            self._reply(["SIMULATOR", "OK"])
        elif cmd == "AT+CGMM":
            self._reply(["VIRTUAL-LTE-MODEM", "OK"])
        elif cmd == "AT+CGMR":
            self._reply(["REV-1.0", "OK"])
        elif cmd == "AT+CGSN":
            self._reply(["123456789012345", "OK"])
        elif cmd == "AT+CPIN?":
            if callable(self.cpin_responses):
                resp = self.cpin_responses(self)
                if resp:
                    self._reply(resp)
            elif self.cpin_responses is not None:
                resp = self.cpin_responses.pop(0) if self.cpin_responses else ["+CPIN: READY", "OK"]
                if resp:
                    self._reply(resp)
            else:
                self._reply(["+CPIN: READY", "OK"])
        elif cmd == "AT+CREG?":
            self._reply([self.creg_resp, "OK"])
        elif cmd == "AT+CEREG?":
            self._reply([self.cereg_resp, "OK"])
        elif cmd == "AT+CSQ":
            self._reply(["+CSQ: 24,0", "OK"])
        elif cmd.startswith("ATD") and cmd.endswith(";"):
            if self.next_dial_response != "OK":
                self._reply([self.next_dial_response])
                self.next_dial_response = "OK"
                return
            self.call_num = cmd[3:-1]
            self.call_dir = 0
            self.call_state = 2
            self._reply(["OK"])
        elif cmd == "AT+CLCC":
            if self.clcc_override is not None:
                lines = self.clcc_override() if callable(self.clcc_override) else list(self.clcc_override)
                self._reply(lines + ["OK"])
            elif self.call_state is not None:
                self._reply([f'+CLCC: 1,{self.call_dir},{self.call_state},0,0,"{self.call_num}",145', "OK"])
            else:
                self._reply(["OK"])
        elif cmd == "ATA":
            self.call_state = 0
            self._reply(["OK"])
        elif cmd in ("AT+CHUP", "ATH"):
            if self.hangup_response == "OK":
                self.call_state = None
            self._reply([self.hangup_response])
        elif cmd.startswith("AT+VTS="):
            self._reply(["OK"])
        elif cmd.startswith("AT+CSMP="):
            params = cmd.split("=", 1)[1].strip()
            if params in self.reject_csmp_values:
                self._reply(["ERROR"])
                return
            parts = [p.strip() for p in params.split(",")]
            if len(parts) >= 4 and parts[3].isdigit():
                self.csmp_dcs = int(parts[3])
            self._reply(["OK"])
        elif cmd.startswith("AT+CMGS="):
            if self.sms_mode != 1:
                self._reply(["ERROR"])
                return
            m = re.match(r'AT\+CMGS="([^"]+)"', cmd)
            addr = m.group(1) if m else ""
            if self.cmgs_force_error:
                self._reply([self.cmgs_force_error])
                return
            if self.require_ucs2_csmp and self.csmp_dcs not in (8, 25):
                self._reply(["+CMS ERROR: Invalid text mode parameter"])
                return
            if self.cmgs_require_ascii_addr:
                is_ucs2_addr = (
                    len(addr) >= 8 and (len(addr) % 4) == 0 and
                    addr.startswith("00") and
                    all(c in "0123456789abcdefABCDEF" for c in addr)
                )
                if is_ucs2_addr:
                    self._reply(["+CMS ERROR: Invalid text mode parameter"])
                    return
            self.cmgs_dest = addr
            self.waiting_cmgs_body = True
            os.write(self.master_fd, self.cmgs_prompt)
        elif cmd.startswith("AT+CMGR="):
            idx = int(cmd.split("=", 1)[1])
            item = self.stored_sms.get(idx)
            if isinstance(item, bytes) and self.sms_mode == 0:
                self._reply([f"+CMGR: 0,,{len(item) - 1 - item[0]}", item.hex().upper(), "OK"])
            elif isinstance(item, tuple) and self.sms_mode == 1:
                sender_ucs2, ts, text_ucs2 = item
                self._reply([f'+CMGR: "REC UNREAD","{sender_ucs2}","","{ts}"', text_ucs2, "OK"])
            else:
                self._reply(["ERROR"])
        elif cmd.startswith("AT+CMGD="):
            self._reply(["OK"])
        else:
            self._reply(["OK"])


def start_logged_process(cmd, stdin=None, env=None, cwd=None):
    logs = []
    proc = subprocess.Popen(
        cmd,
        stdin=stdin,
        env=env,
        cwd=cwd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )

    def _drain():
        try:
            for line in proc.stdout:
                logs.append(line)
        except Exception:
            pass

    t = threading.Thread(target=_drain, daemon=True)
    t.start()
    return proc, logs, t


def run_mm_no_sim_test(bin_path: str):
    print("[1/5] Testing live ModemManager (mmcli -m 0, no SIM) + ClearChat Pro USB + SIP...")
    sip_port = find_free_udp_port()
    ep = MiniSipEndpoint(find_free_udp_port())
    proc, logs, drain_t = start_logged_process(
        [
            bin_path,
            "--modem-backend", "mm",
            "--modem", "0",
            "--audio-in", "ClearChat Pro USB",
            "--audio-out", "ClearChat Pro USB",
            "--audio-in-channel", "0",
            "--audio-out-channel", "left",
            "--sip-listen", f"127.0.0.1:{sip_port}",
            "--sip-aor", f"sip:gsm2sip@127.0.0.1:{sip_port}",
            "--log-level", "info",
        ]
    )
    try:
        time.sleep(1.2)
        assert proc.poll() is None, "gsm2sip exited prematurely in MM mode"

        resp = ep.send_message(sip_port, "+15551234567", "Test SMS")
        assert resp["first"].startswith("SIP/2.0 503 "), f"Expected 503 for SMS without SIM, got {resp['first']}"

        cid = ep.send_invite(sip_port, "+15551234567")
        resp = ep.wait_for(
            lambda p: p["first"].startswith("SIP/2.0 ")
            and not p["first"].startswith("SIP/2.0 1")
            and p["headers"].get("call-id") == cid
        )
        assert resp["first"].startswith("SIP/2.0 503 "), f"Expected 503 for INVITE without SIM, got {resp['first']}"

        proc.send_signal(signal.SIGINT)
        rc = proc.wait(timeout=5)
        drain_t.join(timeout=2)
        out = "".join(logs)
        assert rc == 0, f"Expected clean exit 0, got {rc}\n{out}"
        assert "A7670C-MASL" in out or "no-sim" in out, f"Expected MM modem info in log:\n{out}"
        print("  -> PASS (mmcli -m 0 handled cleanly; 503 returned for INVITE & MESSAGE; clean exit 0)")
    finally:
        if proc.poll() is None:
            proc.kill()
        ep.close()


def run_serial_notification_framing_test(bin_path):
    class NotificationModem(AtModemSimulator):
        def _handle_at(self, cmd):
            if cmd == "AT+CGMI":
                self._reply(['+CMT: "+15551234567",,"26/12/08,10:00:00+00"',
                             "OK", "Simulated Manufacturer", "OK"])
            else:
                super()._handle_at(cmd)

    sim = NotificationModem()
    try:
        probe = subprocess.run(
            [bin_path, "--probe-modem", "--modem-backend", "serial",
             "--serial-port", sim.slave_path],
            capture_output=True, text=True, timeout=10, check=True,
        )
        assert "Manufacturer : Simulated Manufacturer" in probe.stdout, probe.stdout
        assert not any(cmd.startswith(("AT+CMGF", "AT+CNMI")) for cmd in sim.commands)
        print("  -> PASS (voice-only serial probe ignores SMS notifications)")
    finally:
        sim.close()


def run_pty_e2e_tests(bin_path: str, use_null_audio=False, ip="127.0.0.1"):
    print(f"[2/5] Starting PTY AT modem simulator + MM->Serial auto-fallback over {ip}...")
    sim = AtModemSimulator()
    sip_port = find_free_udp_port(ip)
    ep = MiniSipEndpoint(0, ip)
    ipv6 = ep.sdp_family == "IP6"
    listen_host = "[::]" if ipv6 else ep.host
    from_host = "2001:db8::10" if ipv6 else "cellular.example.test"
    if use_null_audio:
        audio = ["--audio-backend", "alsa", "--audio-in", "null", "--audio-out", "null"]
    else:
        audio = ["--audio-in", "ClearChat Pro USB", "--audio-out", "ClearChat Pro USB"]
    proc, logs, drain_t = start_logged_process(
        [
            bin_path,
            "--modem-backend", "auto",
            "--modem", "99",  # non-existent MM index -> triggers automatic fallback to serial_port
            "--serial-port", sim.slave_path,
            *audio,
            "--audio-in-channel", "0",
            "--audio-out-channel", "left",
            "--sip-listen", f"{listen_host}:{sip_port}",
            "--sip-aor", f"sip:gsm2sip@{ep.host}:{sip_port}",
            "--sip-peer", f"sip:uas@{ep.host}:{ep.port}",
            "--sip-from-host", from_host,
            "--sip-auth-user", "gateway",
            "--sip-auth-pass", "message-test-password",
            "--delete-sms",
            "--log-level", "debug",
        ]
    )

    try:
        # Wait until serial initialization finishes
        sim.wait_cmd("AT+CSQ", timeout=8.0)
        time.sleep(0.5)
        assert proc.poll() is None, "gsm2sip exited unexpectedly after fallback"
        print("  -> Auto-fallback MM -> Serial AT initialized successfully!")

        # ---- Test 2: SIP -> GSM Outgoing Call + RTP + DTMF + Hangup ----
        print("[3/5] Testing SIP -> GSM outgoing call, RTP PCMU, DTMF, BYE...")
        cid = ep.send_invite(sip_port, "%2B15551234567", to_user="gsm2sip")
        sim.wait_cmd("ATD+15551234567;", timeout=5.0)
        prov = ep.wait_for(lambda p: p["first"].startswith("SIP/2.0 18") and p["headers"].get("call-id") == cid)
        assert prov["first"].startswith("SIP/2.0 18"), f"Expected 180/183, got {prov['first']}"

        # Simulate remote alerting then answer
        sim.call_state = 3
        time.sleep(0.45)
        sim.call_state = 0

        ok_pkt = ep.wait_for(lambda p: p["first"].startswith("SIP/2.0 200 ") and p["headers"].get("call-id") == cid, timeout=8.0)
        ep.send_ack(sip_port, ok_pkt, "+15551234567")

        assert f"c=IN {ep.sdp_family} {ep.ip}\r\n" in ok_pkt["body"], ok_pkt["body"]
        m = re.search(r"m=audio\s+(\d+)\s+RTP", ok_pkt["body"])
        assert m, f"No audio SDP in 200 OK:\n{ok_pkt['body']}"
        gw_rtp_port = int(m.group(1))

        # Send 15 PCMU RTP packets and verify we receive RTP back from ClearChat Pro USB
        rx_rtp = 0
        ssrc = 0x12345678
        ep.rtp_sock.setblocking(False)
        for seq in range(1, 16):
            hdr = struct.pack(">BBHII", 0x80, 0x00, seq, seq * 160, ssrc)
            ep.rtp_sock.sendto(hdr + b"\xFF" * 160, (ep.ip, gw_rtp_port))
            time.sleep(0.02)
            while True:
                try:
                    ep.rtp_sock.recvfrom(2048)
                    rx_rtp += 1
                except BlockingIOError:
                    break
        assert rx_rtp > 0, "Expected RTP PCMU packets back from gsm2sip capture"

        # Send RFC 4733 DTMF digit '5': start packets (E=0) then end packets (E=1)
        dtmf_ts = 16 * 160
        for idx, (pt_byte, flags, dur) in enumerate([
            (0x80 | 101, 10, 160),
            (101,        10, 320),
            (101,        0x80 | 10, 480),
            (101,        0x80 | 10, 480),
        ]):
            dtmf_hdr = struct.pack(">BBHII", 0x80, pt_byte, 16 + idx, dtmf_ts, ssrc)
            dtmf_pld = struct.pack(">BBH", 5, flags, dur)
            ep.rtp_sock.sendto(dtmf_hdr + dtmf_pld, (ep.ip, gw_rtp_port))
            time.sleep(0.02)
        sim.wait_cmd('AT+VTS="5"', timeout=5.0)

        # Hang up from SIP
        bye_resp = ep.send_bye(sip_port, ok_pkt, "+15551234567")
        assert bye_resp["first"].startswith("SIP/2.0 200 "), f"Expected 200 OK for BYE, got {bye_resp['first']}"
        sim.wait_cmd("AT+CHUP", timeout=5.0)
        # Let the bridge finish the modem hangup before sending the next RING.
        deadline = time.monotonic() + 5
        while not any("modem call event:" in line and "state=terminated" in line for line in logs):
            if proc.poll() is not None or time.monotonic() >= deadline:
                raise AssertionError("bridge did not finish the modem hangup")
            time.sleep(0.02)
        print(f"  -> PASS (SIP->GSM call OK, {rx_rtp} RTP packets received, DTMF '5' -> AT+VTS, BYE -> AT+CHUP)")

        # ---- Test 3: GSM -> SIP Incoming Call + RTP + NO CARRIER -> BYE ----
        print("[4/5] Testing GSM -> SIP incoming call, caller ID, ATA, RTP PCMU, NO CARRIER -> BYE...")
        ep.auto_answer_invite = True
        ep.received_invites.clear()
        ep.received_byes.clear()

        sim.call_dir = 1
        sim.call_num = to_ucs2_hex("+18005550199")
        sim.call_state = 4
        sim.write_urc("RING")
        sim.write_urc(f'+CLIP: "{to_ucs2_hex("+18005550199")}",145')

        sim.wait_cmd("ATA", timeout=8.0)
        assert len(ep.received_invites) >= 1
        invite = ep.received_invites[0]
        assert f"c=IN {ep.sdp_family} {ep.ip}\r\n" in invite["body"], invite["body"]
        inv_from = invite["headers"].get("from", "")
        assert f"<sip:+18005550199@{sip_host(from_host)}>" in inv_from, inv_from

        # Confirm RTP flows on GSM->SIP call too
        rx_rtp_in = 0
        remote_rtp = ep.last_dialog.get("remote_rtp")
        assert remote_rtp, "Missing remote RTP port from gsm2sip INVITE SDP"
        ep.rtp_sock.setblocking(False)
        for seq in range(1, 12):
            hdr = struct.pack(">BBHII", 0x80, 0x00, seq, seq * 160, 0x87654321)
            ep.rtp_sock.sendto(hdr + b"\xFF" * 160, remote_rtp)
            time.sleep(0.02)
            while True:
                try:
                    ep.rtp_sock.recvfrom(2048)
                    rx_rtp_in += 1
                except BlockingIOError:
                    break
        assert rx_rtp_in > 0, "Expected RTP PCMU packets on GSM->SIP call"

        sim.call_state = None
        sim.write_urc("NO CARRIER")
        deadline = time.time() + 5.0
        while not ep.received_byes and time.time() < deadline:
            time.sleep(0.05)
        assert len(ep.received_byes) >= 1, "Expected SIP BYE after modem NO CARRIER"
        print(f"  -> PASS (GSM->SIP call OK, caller ID '{inv_from}', ATA, {rx_rtp_in} RTP packets, NO CARRIER -> BYE)")

        sim.next_dial_response = "BUSY"
        cid = ep.send_invite(sip_port, "*%2306%23")
        final = ep.wait_for(lambda p: p["headers"].get("call-id") == cid
                            and p["first"].startswith("SIP/2.0 ")
                            and not p["first"].startswith("SIP/2.0 1"), timeout=3)
        assert final["first"].startswith("SIP/2.0 486 "), final
        assert "ATD*#06#;" in sim.commands, sim.commands

        # ---- Test 4: Bidirectional UTF-8/UCS2 SMS ----
        print("[5/5] Testing bidirectional UTF-8/UCS2 SMS (SIP->GSM & GSM->SIP +CMT/+CMTI)...")
        resp = ep.send_message(sip_port, "gsm2sip", "@+15559876543   ")
        assert resp["first"].startswith("SIP/2.0 400 "), resp
        resp = ep.send_message(sip_port, "+15559876543", "Test", "X-GSM-To: 123bad\r\n")
        assert resp["first"].startswith("SIP/2.0 400 "), resp
        resp = ep.send_message(sip_port, "+15559876543", "a" * 2048)
        assert resp["first"].startswith("SIP/2.0 413 "), resp
        sms_text_out = "Hello from SIP! 你好"
        msg_resp = ep.send_message(sip_port, "%2B15559876543", sms_text_out)
        assert msg_resp["first"].startswith("SIP/2.0 200 "), f"Expected 200 OK for SIP MESSAGE, got {msg_resp['first']}"

        cmgs_rec = sim.wait_cmd("CMGS_BODY:", timeout=5.0)
        _, cmgs_dest, cmgs_body = cmgs_rec.split(":", 2)
        assert from_ucs2_hex(cmgs_dest) == "+15559876543", f"Unexpected CMGS dest: {cmgs_dest}"
        assert from_ucs2_hex(cmgs_body) == sms_text_out, f"Unexpected CMGS body: {cmgs_body}"

        # Incoming SMS via +CMT
        ep.received_sip_messages.clear()
        sim.write_urc(f'+CMT: "{to_ucs2_hex("+18005550111")}","","26/12/06,00:10:00+00"')
        sim.write_urc(to_ucs2_hex("Reply via CMT 你好"))

        deadline = time.time() + 5.0
        while len(ep.received_sip_messages) < 1 and time.time() < deadline:
            time.sleep(0.05)
        assert len(ep.received_sip_messages) >= 1, "Did not receive SIP MESSAGE for +CMT"
        m1 = ep.received_sip_messages[0]
        assert m1["headers"].get("x-gsm-sender") == "+18005550111"
        assert f"<sip:+18005550111@{sip_host(from_host)}>" in m1["headers"]["from"]
        assert "Reply via CMT 你好" in m1["body"]

        # Incoming SMS via +CMTI -> AT+CMGR
        ep.auto_reply_sms = False
        sim.stored_sms[7] = (
            to_ucs2_hex("+18005550222"),
            "26/12/06,00:11:00+00",
            to_ucs2_hex("Reply via CMGR 世界"),
        )
        sim.write_urc('+CMTI: "SM",7')
        m2 = ep.wait_for(lambda p: p["first"].startswith("MESSAGE ")
                         and "Reply via CMGR" in p["body"])
        assert m2["headers"].get("x-gsm-sender") == "+18005550222"
        assert f"<sip:+18005550222@{sip_host(from_host)}>" in m2["headers"]["from"]
        assert "Reply via CMGR 世界" in m2["body"]
        assert "AT+CPMS=\"SM\"" in sim.commands
        assert "AT+CMGD=7" not in sim.commands
        ep._send_reply(m2, 407, "Proxy Authentication Required", extra_hdrs=(
            'Proxy-Authenticate: Digest realm="test", nonce="sms-test-nonce", algorithm=MD5\r\n'
        ))
        authenticated_sms = ep.wait_for(lambda p: p["headers"].get("call-id") == m2["headers"]["call-id"]
                                        and "proxy-authorization" in p["headers"])
        assert f"<sip:+18005550222@{sip_host(from_host)}>" in authenticated_sms["headers"]["from"]
        assert authenticated_sms["body"] == m2["body"]
        assert "AT+CMGD=7" not in sim.commands
        ep._send_reply(authenticated_sms, 200, "OK")
        sim.wait_cmd("AT+CMGD=7", timeout=5.0)

        sim.stored_sms[8] = (to_ucs2_hex("+18005550222"), "26/12/06,00:11:00+00",
                             to_ucs2_hex("Rejected by SIP"))
        sim.write_urc('+CMTI: "SM",8')
        rejected = ep.wait_for(lambda p: p["first"].startswith("MESSAGE ")
                               and "Rejected by SIP" in p["body"])
        ep._send_reply(rejected, 404, "Not Found")
        print("  -> PASS (SIP->GSM UCS2 SMS & GSM->SIP +CMT/+CMTI UTF-8 SMS all verified)")

        # Shutdown during an established call must also hang up the modem leg.
        cid = ep.send_invite(sip_port, "+15551234569")
        sim.wait_cmd("ATD+15551234569;", timeout=5.0)
        ep.wait_for(lambda p: p["headers"].get("call-id") == cid and
                    p["first"].startswith("SIP/2.0 18"))
        sim.call_state = 0
        final = ep.wait_for(lambda p: p["headers"].get("call-id") == cid and
                            p["first"].startswith("SIP/2.0 200 "))
        ep.send_ack(sip_port, final, "+15551234569")
        prior_hangups = sim.commands.count("AT+CHUP")
        proc.send_signal(signal.SIGINT)
        rc = proc.wait(timeout=5)
        drain_t.join(timeout=2)
        assert rc == 0, f"Expected clean exit 0, got {rc}\n{''.join(logs)}"
        assert sim.commands.count("AT+CHUP") == prior_hangups + 1
        assert "AT+CMGD=8" not in sim.commands
    except Exception:
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=3)
        except Exception:
            proc.kill()
        drain_t.join(timeout=2)
        print("=== gsm2sip output on failure ===")
        print("".join(logs))
        raise
    finally:
        if proc.poll() is None:
            proc.kill()
        ep.close()
        sim.close()


def run_registration_test(bin_path, ip="127.0.0.1"):
    print(f"Testing upstream SIP registration with a local Digest challenge over {ip}...")
    sim = AtModemSimulator()
    registrar = MiniSipEndpoint(0, ip)
    sip_port = find_free_udp_port(ip)
    username = "registration-test"
    password = "test;password"
    realm = "gsm2sip-test"
    nonce = "gsm2sip-test-nonce"
    proc, logs, drain_t = start_logged_process([
        bin_path, "--modem-backend", "serial", "--serial-port", sim.slave_path,
        "--sip-listen", f"{registrar.host}:{sip_port}",
        "--sip-aor", f"sip:gsm2sip@{registrar.host}:{registrar.port}",
        "--sip-auth-user", username, "--sip-auth-pass", password,
        "--sip-regint", "300", "--sip-no-catchall",
    ])
    try:
        def register(pkt):
            return pkt["first"].startswith("REGISTER ")

        request = registrar.wait_for(register, timeout=5)
        registrar._send_reply(request, 401, "Unauthorized", extra_hdrs=(
            f'WWW-Authenticate: Digest realm="{realm}", nonce="{nonce}", algorithm=MD5\r\n'
        ))
        authenticated = registrar.wait_for(
            lambda pkt: register(pkt) and "authorization" in pkt["headers"], timeout=5)
        auth = dict(re.findall(r'(\w+)="([^"]*)"', authenticated["headers"]["authorization"]))
        assert auth["username"] == username
        uri = authenticated["first"].split()[1]
        ha1 = hashlib.md5(f"{username}:{realm}:{password}".encode()).hexdigest()
        ha2 = hashlib.md5(f"REGISTER:{uri}".encode()).hexdigest()
        assert auth["response"] == hashlib.md5(f"{ha1}:{nonce}:{ha2}".encode()).hexdigest()
        contact = authenticated["headers"]["contact"].split(";expires=", 1)[0]
        registrar._send_reply(authenticated, 200, "OK", contact=f"{contact};expires=1")

        rejected = registrar.send_message(sip_port, "+15551234567", "Unknown user")
        assert rejected["first"].startswith("SIP/2.0 404 "), rejected
        refresh = registrar.wait_for(
            lambda pkt: register(pkt) and int(pkt["headers"]["cseq"].split()[0]) >
            int(authenticated["headers"]["cseq"].split()[0]), timeout=5)
        registrar._send_reply(refresh, 503, "Service Unavailable")
        deadline = time.monotonic() + 3.0
        while not any("SIP registration lost" in line and "503 Service Unavailable" in line for line in logs):
            assert time.monotonic() < deadline, "".join(logs)
            time.sleep(0.02)
        proc.send_signal(signal.SIGINT)
        assert proc.wait(timeout=5) == 0
        drain_t.join(timeout=2)
        assert "SIP registration OK" in "".join(logs), "".join(logs)
        assert "registering SIP account" in "".join(logs), "".join(logs)
        print("  -> PASS (REGISTER, Digest credentials, registration loss, and catchall disabled)")
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        registrar.close()
        sim.close()


def run_local_registration_test(bin_path, ip="127.0.0.1"):
    print(f"Testing phone registration and routing by registered contact over {ip}...")
    sim = AtModemSimulator()
    phone = MiniSipEndpoint(0, ip)
    other = MiniSipEndpoint(0, ip)
    sip_port = find_free_udp_port(ip)
    local_address = f"{phone.host}:{sip_port}"
    username, password = "desk", "test;register"
    process, logs, drain = start_logged_process([
        bin_path, "--modem-backend", "serial", "--serial-port", sim.slave_path,
        "--sip-listen", local_address, "--sip-aor", f"sip:gsm2sip@{local_address}",
        "--sip-account", username,
        "--sip-account-password", password, "--delete-sms", "--audio-backend", "alsa",
        "--audio-in", "null", "--audio-out", "null",
    ])

    def authorize(response, secret, nc=1):
        challenge = response["headers"]["www-authenticate"]
        fields = dict(re.findall(r'(\w+)="([^"]*)"', challenge))
        realm, nonce = fields["realm"], fields["nonce"]
        uri = f"sip:{local_address}"
        cnonce = "phone-test"
        nc = f"{nc:08x}"
        ha1 = hashlib.md5(f"{username}:{realm}:{secret}".encode()).hexdigest()
        ha2 = hashlib.md5(f"REGISTER:{uri}".encode()).hexdigest()
        hashed = hashlib.md5(f"{ha1}:{nonce}:{nc}:{cnonce}:auth:{ha2}".encode()).hexdigest()
        return (f'Authorization: Digest username="{username}", realm="{realm}", '
                f'nonce="{nonce}", uri="{uri}", response="{hashed}", algorithm=MD5, '
                f'qop=auth, nc={nc}, cnonce="{cnonce}"\r\n')

    def status(response, code):
        assert response["first"].startswith(f"SIP/2.0 {code} "), response

    def modem_sms(text):
        sim.write_urc(f'+CMT: "{to_ucs2_hex("+18005550199")}","","26/12/06,00:10:00+00"')
        sim.write_urc(to_ucs2_hex(text))

    def ring_while_offline(number):
        sim.call_dir, sim.call_state = 1, 4
        sim.call_num = to_ucs2_hex(number)
        sim.write_urc("RING")
        sim.write_urc(f'+CLIP: "{sim.call_num}",145')
        wait_for_log(f"waiting for a SIP phone to register for GSM call number='{number}'")
        assert not any(cmd in ("ATA", "AT+CHUP", "ATH") for cmd in sim.commands)

    def wait_for_log(message):
        deadline = time.monotonic() + 5
        while not any(message in line for line in logs):
            assert process.poll() is None and time.monotonic() < deadline, "".join(logs)
            time.sleep(0.02)

    try:
        sim.wait_cmd("AT+CSQ")
        status(phone.send_message(sip_port, "12025550100", "Before registration"), 403)
        invite = phone.send_invite(sip_port, "12025550100")
        status(phone.wait_for(lambda p: p["headers"].get("call-id") == invite), 403)
        assert not any(cmd.startswith("ATD") for cmd in sim.commands)

        queued_texts = ("First SMS before registration", "Stored SMS before registration")
        phone.auto_reply_sms = False
        modem_sms(queued_texts[0])
        sim.stored_sms[7] = (to_ucs2_hex("+18005550222"), "26/12/06,00:11:00+00",
                             to_ucs2_hex(queued_texts[1]))
        sim.write_urc('+CMTI: "SM",7')
        deadline = time.monotonic() + 5
        while sum("until a SIP phone registers" in line for line in logs) < len(queued_texts):
            if process.poll() is not None or time.monotonic() >= deadline:
                raise AssertionError("gateway did not queue the SMS before registration")
            time.sleep(0.02)

        missed_caller = "+18005550333"
        ring_while_offline(missed_caller)
        sim.call_state = None
        sim.write_urc("NO CARRIER")
        wait_for_log(f"queued missed-call SMS for GSM call number='{missed_caller}'")

        # The Contact advertises an address different from the phone's UDP source.
        contact = "Contact: <sip:desk@192.0.2.5:5060>;expires=300\r\n"
        status(phone.send_register(sip_port, "unknown", contact, "unknown-register", 1), 404)
        challenge = phone.send_register(sip_port, username, contact, "phone-register", 1)
        status(challenge, 401)
        failed = authorize(challenge, "wrong")
        status(phone.send_register(sip_port, username, contact, "phone-register", 2, failed), 403)
        assert not phone.received_sip_messages
        assert not phone.received_invites
        correct = authorize(challenge, password)
        accepted = phone.send_register(sip_port, username, contact, "phone-register", 3, correct)
        status(accepted, 200)
        assert accepted["headers"]["contact"] == "<sip:desk@192.0.2.5:5060>;expires=300"

        queued_texts += ("Missed call",)
        for text, sender in zip(queued_texts, ("+18005550199", "+18005550222", missed_caller)):
            sms = phone.wait_for(lambda p: p["first"].startswith("MESSAGE ")
                                 and p["headers"].get("x-gsm-sender") == sender)
            assert text in sms["body"], sms
            assert f"<sip:{sender}@123456789012345>" in sms["headers"]["from"]
            assert "AT+CMGD=7" not in sim.commands
            phone._send_reply(sms, 200, "OK")
        sim.wait_cmd("AT+CMGD=7")
        phone.auto_reply_sms = True
        assert all(text in pkt["body"]
                   for text, pkt in zip(queued_texts, phone.received_sip_messages))
        assert not phone.received_invites

        status(phone.send_register(sip_port, username, contact, "replayed-register", 1, correct), 403)

        status(phone.send_message(sip_port, "12025550100", "Registered phone"), 200)
        sim.wait_cmd("CMGS_BODY:")
        status(other.send_message(sip_port, "12025550100", "Other source"), 403)

        sim.next_dial_response = "BUSY"
        invite = phone.send_invite(sip_port, "12025550100")
        status(phone.wait_for(lambda p: p["headers"].get("call-id") == invite
                              and not p["first"].startswith("SIP/2.0 1")), 486)
        sim.wait_cmd("ATD12025550100;")

        short_contact = f"Contact: <sip:desk@{other.host}:{other.port}>;expires=2\r\n"
        short_challenge = other.send_register(sip_port, username, short_contact, "other-register", 1)
        status(short_challenge, 401)
        status(other.send_register(sip_port, username, short_contact, "other-register", 2,
                                   authorize(short_challenge, password)), 200)
        modem_sms("Most recent registration")
        other.wait_for(lambda p: p["first"].startswith("MESSAGE ")
                       and "Most recent registration" in p["body"])

        refreshed = contact.replace("expires=300", "expires=1")
        status(phone.send_register(sip_port, username, refreshed, "phone-register", 4,
                                   authorize(challenge, password, nc=2)), 200)
        deregister = "Contact: <sip:desk@192.0.2.5:5060>;expires=0\r\n"
        status(phone.send_register(sip_port, username, deregister, "phone-register", 5,
                                   authorize(challenge, password, nc=3)), 200)
        status(phone.send_message(sip_port, "12025550100", "After deregistering"), 403)
        time.sleep(2)
        status(other.send_message(sip_port, "12025550100", "After expiry"), 403)

        live_caller = "+18005550444"
        phone.auto_answer_invite = True
        ring_while_offline(live_caller)
        assert not phone.received_invites
        status(phone.send_register(sip_port, username, contact, "phone-register", 6,
                                   authorize(challenge, password, nc=4)), 200)
        invite = phone.wait_for(lambda p: p["first"].startswith("INVITE sip:desk@"))
        assert f"<sip:{live_caller}@123456789012345>" in invite["headers"]["from"]
        sim.wait_cmd("ATA")
        modem_sms("Incoming text to registered phone")
        sms = phone.wait_for(lambda p: p["first"].startswith("MESSAGE ")
                             and "Incoming text to registered phone" in p["body"])
        assert "<sip:+18005550199@123456789012345>" in sms["headers"]["from"]
        sim.call_state = None
        sim.write_urc("NO CARRIER")
        phone.wait_for(lambda p: p["first"].startswith("BYE "))

        clear = "Contact: *\r\nExpires: 0\r\n"
        response = phone.send_register(sip_port, username, clear, "phone-register", 7,
                                       authorize(challenge, password, nc=5))
        status(response, 200)
        assert "contact" not in response["headers"]
        for text in queued_texts:
            assert len({p["headers"]["call-id"] for p in phone.received_sip_messages
                        if text in p["body"]}) == 1
        assert len({p["headers"]["call-id"] for p in phone.received_invites}) == 1
        assert all(p["headers"].get("x-gsm-sender") != live_caller for p in phone.received_sip_messages)
        process.send_signal(signal.SIGINT)
        assert process.wait(timeout=5) == 0
        drain.join(timeout=2)
        for entry in ("registered SIP account 'desk'", "refreshed registration for SIP account 'desk'",
                      "SIP phone unregistered account 'desk'", "SIP registration expired for account 'desk'"):
            assert any(entry in line for line in logs), "".join(logs)
        print("  -> PASS (registration, queued SMS and missed calls, and live call forwarding)")
    except Exception:
        print("=== gsm2sip output on failure ===")
        print("".join(logs))
        raise
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()
        drain.join(timeout=2)
        phone.close()
        other.close()
        sim.close()


def run_stale_registration_test(bin_path, ip="127.0.0.1"):
    print(f"Testing calls to an unresponsive registered phone over {ip}...")
    phone = MiniSipEndpoint(0, ip)
    phone.manual_invite_answer = True
    port = find_free_udp_port(ip)
    process, logs, drain = start_logged_process([
        bin_path, "--modem-backend", "dummy", "--audio-backend", "alsa",
        "--audio-in", "null", "--audio-out", "null", "--log-level", "debug",
        "--sip-listen", f"{phone.host}:{port}",
        "--sip-account", "desk", "--sip-account-ip", ip,
    ], stdin=subprocess.PIPE)

    def wait_for_log(message, timeout=5):
        deadline = time.monotonic() + timeout
        while not any(message in line for line in logs):
            assert process.poll() is None and time.monotonic() < deadline, message
            time.sleep(0.02)

    def register(cseq):
        contact = f"Contact: <sip:desk@{phone.host}:{phone.port}>;expires=300\r\n"
        response = phone.send_register(port, "desk", contact, "stale-registration", cseq)
        assert response["first"].startswith("SIP/2.0 200 "), response

    def command(text):
        process.stdin.write(text + "\n")
        process.stdin.flush()

    def wait_for_invite(number, previous=None):
        return phone.wait_for(lambda p: p["first"].startswith("INVITE ")
                              and f"<sip:{number}@dummy>" in p["headers"]["from"]
                              and p["headers"].get("call-id") != previous)

    try:
        wait_for_log("bridge running")
        register(1)

        for cseq, caller in enumerate(("+12025550180", "+12025550181"), start=2):
            before_call = int(time.time())
            command(f"call {caller}")
            wait_for_invite(caller)
            after_invite = int(time.time())
            if cseq == 3:
                wait_for_log("SIP phone unreachable", timeout=8)
            command("hangup")
            wait_for_log(f"queued missed-call SMS for GSM call number='{caller}'")
            assert not any(p["headers"].get("x-gsm-sender") == caller
                           for p in phone.received_sip_messages)
            register(cseq)
            missed = phone.wait_for(lambda p: p["first"].startswith("MESSAGE ")
                                    and p["headers"].get("x-gsm-sender") == caller)
            _, marker, timestamp = missed["body"].partition("Missed call at ")
            assert marker, missed
            call_time = timegm(time.strptime(timestamp, "%Y-%m-%d %H:%M:%S UTC"))
            assert before_call <= call_time <= after_invite, missed
            assert f"<sip:{caller}@dummy>" in missed["headers"]["from"], missed

        responding_caller = "+12025550182"
        command(f"call {responding_caller}")
        phone._send_reply(wait_for_invite(responding_caller), 100, "Trying")
        wait_for_log("received SIP response 100 to outgoing INVITE")
        command("hangup")
        wait_for_log(f"GSM call ended number='{responding_caller}'")
        register(4)

        live_caller = "+12025550183"
        command(f"call {live_caller}")
        stale_invite = wait_for_invite(live_caller)["headers"]["call-id"]
        register(5)
        live_invite = wait_for_invite(live_caller, previous=stale_invite)
        phone.manual_invite_answer = False
        phone.auto_answer_invite = True
        phone._handle_incoming_invite(live_invite)
        wait_for_log(f"GSM call answered number='{live_caller}'")
        command("hangup")
        phone.wait_for(lambda p: p["first"].startswith("BYE ")
                       and p["headers"].get("call-id") == live_invite["headers"]["call-id"])
        register(6)
        assert len({p["headers"]["call-id"] for p in phone.received_sip_messages}) == 2

        process.send_signal(signal.SIGINT)
        assert process.wait(timeout=5) == 0
        print("  -> PASS (missed calls before and after timeout, and reconnect during call setup)")
    except Exception:
        print("".join(logs))
        raise
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()
        process.stdin.close()
        drain.join(timeout=2)
        phone.close()


def run_passwordless_registration_test(bin_path):
    print("Testing passwordless registration from a configured IP...")
    phone = MiniSipEndpoint(find_free_udp_port())
    other = MiniSipEndpoint(find_free_udp_port(), "127.0.0.2")
    port = find_free_udp_port()
    process, logs, drain = start_logged_process([
        bin_path, "--modem-backend", "dummy", "--audio-backend", "alsa",
        "--audio-in", "null", "--audio-out", "null",
        "--sip-listen", f"127.0.0.1:{port}",
        "--sip-account", "10000", "--sip-account-ip", "127.0.0.1",
    ], stdin=subprocess.PIPE)
    try:
        deadline = time.monotonic() + 3
        while not any("bridge running" in line for line in logs):
            if process.poll() is not None or time.monotonic() >= deadline:
                raise AssertionError("dummy registrar did not start")
            time.sleep(0.02)

        contact = f"Contact: <sip:10000-generated@{phone.ip}:{phone.port}>\r\n"
        rejected = other.send_register(port, "10000", contact, "wrong-source", 1,
                                       server_ip="127.0.0.1")
        assert rejected["first"].startswith("SIP/2.0 403 "), rejected
        accepted = phone.send_register(port, "10000", contact, "allowed-source", 1)
        assert accepted["first"].startswith("SIP/2.0 200 "), accepted
        assert "www-authenticate" not in accepted["headers"]

        process.stdin.write("sms +12025550100 Passwordless registration test\n"
                            "call +12025550100\n")
        process.stdin.flush()
        msg_pkt = phone.wait_for(lambda p: p["first"].startswith("MESSAGE sip:10000-generated@")
                                 and "Passwordless registration test" in p["body"])
        assert "<sip:+12025550100@dummy>" in msg_pkt["headers"]["from"], msg_pkt
        inv_pkt = phone.wait_for(lambda p: p["first"].startswith("INVITE sip:10000-generated@"))
        assert "<sip:+12025550100@dummy>" in inv_pkt["headers"]["from"], inv_pkt
        process.send_signal(signal.SIGINT)
        assert process.wait(timeout=5) == 0
        print("  -> PASS (source IP restriction, dummy From host, and routing to registered Contact)")
    except Exception:
        print("".join(logs))
        raise
    finally:
        process.stdin.close()
        if process.poll() is None:
            process.kill()
            process.wait()
        drain.join(timeout=2)
        phone.close()
        other.close()


def write_dummy_voice_fixture(directory):
    # Give the RTP tests a known silence-to-tone transition. The bundled
    # playback file starts with audio and can change independently of the tests.
    rate = 8000
    tone = [int(10000 * math.sin(i * math.tau * 440 / rate))
            for i in range(3 * rate)]
    path = Path(directory) / "tests" / "voice.wav"
    path.parent.mkdir()
    with wave.open(str(path), "wb") as wav:
        wav.setparams((1, 2, rate, 0, "NONE", "not compressed"))
        wav.writeframes(bytes(2 * rate) + struct.pack(f"<{len(tone)}h", *tone))


def run_dummy_test(bin_path, voice_fixture_dir):
    print("Testing the dummy modem without cellular or audio hardware...")
    phone = MiniSipEndpoint(find_free_udp_port())
    sip_port = find_free_udp_port()
    process, logs, drain = start_logged_process([
        bin_path, "--modem-backend", "dummy",
        "--audio-backend", "alsa", "--audio-in", "null", "--audio-out", "null",
        "--sip-listen", f"127.0.0.1:{sip_port}",
        "--sip-peer", f"sip:phone@127.0.0.1:{phone.port}",
        "--sip-from-host", "cellular.example.test",
    ], stdin=subprocess.PIPE, cwd=voice_fixture_dir)

    def command(line):
        process.stdin.write(line + "\n")
        process.stdin.flush()

    try:
        deadline = time.monotonic() + 3
        while not any("bridge running" in line for line in logs):
            if process.poll() is not None or time.monotonic() >= deadline:
                raise AssertionError("dummy backend did not start")
            time.sleep(0.02)

        number = "+12025550100"
        drain_rtp(phone.rtp_sock)
        call_id = phone.send_invite(sip_port, number)
        phone.wait_for(lambda p: p["headers"].get("call-id") == call_id
                       and p["first"].startswith("SIP/2.0 180 "))
        answer = phone.wait_for(lambda p: p["headers"].get("call-id") == call_id
                                 and p["first"].startswith("SIP/2.0 200 "))
        phone.send_ack(sip_port, answer, number)

        pkts_out, samples_out = collect_pcmu_samples(phone.rtp_sock, 2.7)
        assert pkts_out >= 100, f"Expected >= 100 PCMU RTP packets, got {pkts_out}"
        assert len(samples_out) >= 20000, f"Expected >= 20000 samples, got {len(samples_out)}"
        lead_peak, lead_rms = pcm_stats(samples_out[:4000])
        voice_peak, voice_rms = pcm_stats(samples_out[14400:])
        assert lead_rms < 50.0, f"Expected near-silent lead-in, got rms={lead_rms:.1f} peak={lead_peak}"
        assert voice_peak > 5000 and voice_rms > 1000.0, (
            f"Expected WAV tone in SIP stream, got peak={voice_peak} rms={voice_rms:.1f}"
        )

        assert phone.send_bye(sip_port, answer, number)["first"].startswith("SIP/2.0 200 ")
        assert phone.send_message(sip_port, number, "SMS to dummy")["first"].startswith("SIP/2.0 200 ")
        utf8_sms = 'Hello from SIP 你好\r\nsecond "line" \\path\t\x1b'
        assert phone.send_message(sip_port, number, utf8_sms)["first"].startswith("SIP/2.0 200 ")

        command(f"sms {number} Incoming test message 世界")
        sms = phone.wait_for(lambda p: p["first"].startswith("MESSAGE "))
        assert "<sip:+12025550100@cellular.example.test>" in sms["headers"]["from"]
        assert "Incoming test message 世界" in sms["body"]

        drain_rtp(phone.rtp_sock)
        phone.auto_answer_invite = True
        command(f"call {number}")
        invite = phone.wait_for(lambda p: p["first"].startswith("INVITE "))
        assert "<sip:+12025550100@cellular.example.test>" in invite["headers"]["from"]
        incoming_id = invite["headers"]["call-id"]
        phone.wait_for(lambda p: p["headers"].get("call-id") == incoming_id
                       and p["first"].startswith("ACK "))

        pkts_in, samples_in = collect_pcmu_samples(phone.rtp_sock, 2.7)
        assert pkts_in >= 100, f"Expected >= 100 PCMU RTP packets on incoming call, got {pkts_in}"
        assert len(samples_in) >= 20000, f"Expected >= 20000 samples on incoming call, got {len(samples_in)}"
        in_lead_peak, in_lead_rms = pcm_stats(samples_in[:4000])
        in_voice_peak, in_voice_rms = pcm_stats(samples_in[14400:])
        assert in_lead_rms < 50.0, f"Expected rewound lead-in silence, got rms={in_lead_rms:.1f} peak={in_lead_peak}"
        assert in_voice_peak > 5000 and in_voice_rms > 1000.0, (
            f"Expected WAV tone on incoming call, got peak={in_voice_peak} rms={in_voice_rms:.1f}"
        )

        command("hangup")
        phone.wait_for(lambda p: p["headers"].get("call-id") == incoming_id
                       and p["first"].startswith("BYE "))
        process.stdin.close()
        assert phone.send_message(sip_port, number, "After stdin closes")["first"].startswith("SIP/2.0 200 ")
        deadline = time.monotonic() + 2.0
        while not any("After stdin closes" in line for line in logs):
            if time.monotonic() >= deadline:
                raise AssertionError(f"Post-stdin-close SMS not displayed in console:\n{''.join(logs)}")
            time.sleep(0.02)
        process.send_signal(signal.SIGINT)
        assert process.wait(timeout=5) == 0
        drain.join(timeout=2)
        for event in ("outgoing GSM call", "incoming GSM call", "GSM call answered",
                      "GSM call ended", "SIP call closed for GSM"):
            assert any(f"{event} number='{number}'" in line for line in logs), "".join(logs)
        expected_body = r'text="Hello from SIP 你好\r\nsecond \"line\" \\path\t\x1b"'
        for event in ("SMS received from SIP", "SMS sent to GSM"):
            assert any(f'{event} number="{number}"' in line and expected_body in line
                       for line in logs), "".join(logs)
        for event in ("SMS received from GSM", "SMS sent to SIP"):
            assert any(f'{event} number="{number}"' in line and "Incoming test message 世界" in line
                       for line in logs), "".join(logs)
        print(f"  -> PASS (calls, voice.wav RTP {pkts_out}/{pkts_in} pkts, and SMS console output)")
    except Exception:
        print("".join(logs))
        raise
    finally:
        process.stdin.close()
        if process.poll() is None:
            process.kill()
            process.wait()
        drain.join(timeout=2)
        phone.close()


def run_sip_connection_loss_test(bin_path):
    print("Testing default logging when a SIP TCP connection is reset...")
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as peer:
        peer.bind(("127.0.0.1", 0))
        peer.listen()
        peer.settimeout(5)
        peer_port = peer.getsockname()[1]
        sip_port = find_free_udp_port()
        process, logs, drain = start_logged_process([
            bin_path, "--modem-backend", "dummy",
            "--audio-backend", "alsa", "--audio-in", "null", "--audio-out", "null",
            "--sip-listen", f"127.0.0.1:{sip_port}",
            "--sip-peer", f"sip:phone@127.0.0.1:{peer_port};transport=tcp",
        ], stdin=subprocess.PIPE)
        try:
            number = "+12025550123"
            process.stdin.write(f"call {number}\n")
            process.stdin.flush()
            conn, _ = peer.accept()
            with conn:
                conn.settimeout(5)
                with conn.makefile("rb") as stream:
                    assert stream.readline().startswith(b"INVITE ")
                conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            deadline = time.monotonic() + 5
            while not (any("SIP connection lost" in line and f":{peer_port}" in line for line in logs)
                       and any(f"SIP call closed for GSM number='{number}'" in line for line in logs)):
                assert time.monotonic() < deadline, "".join(logs)
                time.sleep(0.02)
            process.send_signal(signal.SIGINT)
            assert process.wait(timeout=5) == 0
            print("  -> PASS (TCP loss and affected GSM number logged at INFO/WARN)")
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
            process.stdin.close()
            drain.join(timeout=2)


def run_dummy_early_media_test(bin_path, voice_fixture_dir):
    print("Testing dummy voice stays silent during early media and plays on connect...")
    phone = MiniSipEndpoint(find_free_udp_port())
    phone.manual_invite_answer = True
    sip_port = find_free_udp_port()
    process, logs, drain = start_logged_process([
        bin_path, "--modem-backend", "dummy",
        "--audio-backend", "alsa", "--audio-in", "null", "--audio-out", "null",
        "--sip-listen", f"127.0.0.1:{sip_port}",
        "--sip-peer", f"sip:phone@127.0.0.1:{phone.port}",
    ], stdin=subprocess.PIPE, cwd=voice_fixture_dir)

    try:
        deadline = time.monotonic() + 3
        while not any("bridge running" in line for line in logs):
            if process.poll() is not None or time.monotonic() >= deadline:
                raise AssertionError("dummy backend did not start")
            time.sleep(0.02)

        number = "+12025550100"
        drain_rtp(phone.rtp_sock)
        process.stdin.write(f"call {number}\n")
        process.stdin.flush()
        invite = phone.wait_for(lambda p: p["first"].startswith("INVITE "))
        incoming_id = invite["headers"]["call-id"]

        sdp = (
            "v=0\r\n"
            f"o=uas 1234 1234 IN {phone.sdp_family} {phone.ip}\r\n"
            "s=test\r\n"
            f"c=IN {phone.sdp_family} {phone.ip}\r\n"
            "t=0 0\r\n"
            f"m=audio {phone.rtp_port} RTP/AVP 0 101\r\n"
            "a=rtpmap:0 PCMU/8000\r\n"
            "a=rtpmap:101 telephone-event/8000\r\n"
            "a=fmtp:101 0-15\r\n"
            "a=sendrecv\r\n"
        )
        phone._send_reply(
            invite, 183, "Session Progress", body=sdp,
            extra_hdrs="Content-Type: application/sdp\r\n",
        )
        early_pkts, early_samples = collect_pcmu_samples(phone.rtp_sock, 2.2)
        if early_samples:
            early_peak, _ = pcm_stats(early_samples)
            assert early_peak == 0, f"Expected silence during early media, got peak={early_peak} ({early_pkts} pkts)"

        phone._send_reply(
            invite, 200, "OK", body=sdp,
            extra_hdrs="Content-Type: application/sdp\r\n",
        )
        phone.wait_for(lambda p: p["headers"].get("call-id") == incoming_id
                       and p["first"].startswith("ACK "))
        drain_rtp(phone.rtp_sock)

        pkts, samples = collect_pcmu_samples(phone.rtp_sock, 2.7)
        assert pkts >= 100, f"Expected >= 100 PCMU RTP packets after connect, got {pkts}"
        assert len(samples) >= 20000, f"Expected >= 20000 samples after connect, got {len(samples)}"
        lead_peak, lead_rms = pcm_stats(samples[:4000])
        voice_peak, voice_rms = pcm_stats(samples[14400:])
        assert lead_rms < 50.0, f"Expected voice.wav to start at 0s on connect, got rms={lead_rms:.1f} peak={lead_peak}"
        assert voice_peak > 5000 and voice_rms > 1000.0, (
            f"Expected WAV tone after connect, got peak={voice_peak} rms={voice_rms:.1f}"
        )

        process.stdin.write("hangup\n")
        process.stdin.flush()
        phone.wait_for(lambda p: p["headers"].get("call-id") == incoming_id
                       and p["first"].startswith("BYE "))
        process.send_signal(signal.SIGINT)
        assert process.wait(timeout=5) == 0
        print("  -> PASS (silent during 183 early media, voice.wav plays from 0s after connect)")
    except Exception:
        print("".join(logs))
        raise
    finally:
        process.stdin.close()
        if process.poll() is None:
            process.kill()
            process.wait()
        drain.join(timeout=2)
        phone.close()


def run_dual_stack_test(bin_path):
    print("Testing IPv4 and IPv6 on the same UDP and TCP SIP port...")
    port = find_free_udp_port()
    process, logs, drain = start_logged_process([
        bin_path, "--modem-backend", "dummy", "--audio-backend", "alsa",
        "--audio-in", "null", "--audio-out", "null", "--sip-listen", f"[::]:{port}",
    ], stdin=subprocess.PIPE)

    try:
        deadline = time.monotonic() + 3
        while not any("bridge running" in line for line in logs):
            if process.poll() is not None or time.monotonic() >= deadline:
                raise AssertionError("dual-stack listener did not start")
            time.sleep(0.02)

        for ip in ("127.0.0.1", "::1"):
            phone = MiniSipEndpoint(0, ip)
            try:
                reply = phone.send_message(port, "12025550100", "UDP test")
                assert reply["first"].startswith("SIP/2.0 200 "), reply
            finally:
                phone.close()

            with socket.create_connection((ip, port), timeout=3) as client:
                source = f"{sip_host(ip)}:{client.getsockname()[1]}"
                target = f"sip:12025550100@{sip_host(ip)}:{port}"
                request = (
                    f"MESSAGE {target} SIP/2.0\r\n"
                    f"Via: SIP/2.0/TCP {source};branch=z9hG4bK-{time.time_ns()};rport\r\n"
                    f"From: <sip:phone@{source}>;tag=tcp\r\n"
                    f"To: <{target}>\r\n"
                    "Max-Forwards: 70\r\n"
                    f"Call-ID: tcp-{time.time_ns()}\r\n"
                    "CSeq: 1 MESSAGE\r\n"
                    "Content-Type: text/plain\r\n"
                    "Content-Length: 8\r\n\r\nTCP test"
                )
                client.sendall(request.encode("ascii"))
                with client.makefile("rb") as response:
                    status = response.readline()
                    assert status.startswith(b"SIP/2.0 200 "), status

        process.send_signal(signal.SIGINT)
        assert process.wait(timeout=5) == 0
        print("  -> PASS (UDP and TCP requests over both address families)")
    except Exception:
        print("".join(logs))
        raise
    finally:
        process.stdin.close()
        if process.poll() is None:
            process.kill()
            process.wait()
        drain.join(timeout=2)


def run_mm_mock_dbus_test(bin_path):
    if not shutil.which("dbus-daemon"):
        print("Skipping mock ModemManager D-Bus test (dbus-daemon unavailable)")
        return
    try:
        from gi.repository import Gio, GLib
    except Exception as exc:
        print(f"Skipping mock ModemManager D-Bus test (PyGObject Gio unavailable: {exc})")
        return

    print("Testing ModemManager default IMEI From host and empty-number UPDATE/re-INVITE refresh...")

    OBJMGR_XML = """
    <node>
      <interface name="org.freedesktop.DBus.ObjectManager">
        <method name="GetManagedObjects">
          <arg type="a{oa{sa{sv}}}" name="object_paths_interfaces_and_properties" direction="out"/>
        </method>
        <signal name="InterfacesAdded">
          <arg type="o" name="object_path"/>
          <arg type="a{sa{sv}}" name="interfaces_and_properties"/>
        </signal>
        <signal name="InterfacesRemoved">
          <arg type="o" name="object_path"/>
          <arg type="as" name="interfaces"/>
        </signal>
      </interface>
    </node>"""

    MODEM_XML = """
    <node>
      <interface name="org.freedesktop.ModemManager1.Modem">
        <property name="Sim" type="o" access="read"/>
        <property name="State" type="i" access="read"/>
        <property name="StateFailedReason" type="u" access="read"/>
        <property name="Manufacturer" type="s" access="read"/>
        <property name="Model" type="s" access="read"/>
        <property name="Revision" type="s" access="read"/>
        <property name="EquipmentIdentifier" type="s" access="read"/>
        <property name="OwnNumbers" type="as" access="read"/>
        <property name="SignalQuality" type="(ub)" access="read"/>
      </interface>
      <interface name="org.freedesktop.ModemManager1.Modem.Modem3gpp">
        <property name="OperatorName" type="s" access="read"/>
      </interface>
      <interface name="org.freedesktop.ModemManager1.Modem.Voice">
        <method name="ListCalls">
          <arg type="ao" name="result" direction="out"/>
        </method>
        <method name="CreateCall">
          <arg type="a{sv}" name="properties" direction="in"/>
          <arg type="o" name="path" direction="out"/>
        </method>
        <method name="DeleteCall">
          <arg type="o" name="path" direction="in"/>
        </method>
        <signal name="CallAdded">
          <arg type="o" name="path"/>
        </signal>
        <signal name="CallDeleted">
          <arg type="o" name="path"/>
        </signal>
        <property name="Calls" type="ao" access="read"/>
      </interface>
      <interface name="org.freedesktop.ModemManager1.Modem.Messaging">
        <method name="List">
          <arg type="ao" name="result" direction="out"/>
        </method>
        <method name="Create">
          <arg type="a{sv}" name="properties" direction="in"/>
          <arg type="o" name="path" direction="out"/>
        </method>
        <method name="Delete">
          <arg type="o" name="path" direction="in"/>
        </method>
        <signal name="Added">
          <arg type="o" name="path"/>
          <arg type="b" name="received"/>
        </signal>
        <signal name="Deleted">
          <arg type="o" name="path"/>
        </signal>
        <property name="Messages" type="ao" access="read"/>
      </interface>
    </node>"""

    CALL_XML = """
    <node>
      <interface name="org.freedesktop.ModemManager1.Call">
        <method name="Start"/>
        <method name="Accept"/>
        <method name="Hangup"/>
        <method name="SendDtmf">
          <arg type="s" name="dtmf" direction="in"/>
        </method>
        <signal name="StateChanged">
          <arg type="i" name="old"/>
          <arg type="i" name="new"/>
          <arg type="u" name="reason"/>
        </signal>
        <signal name="DtmfReceived">
          <arg type="s" name="dtmf"/>
        </signal>
        <property name="State" type="i" access="read"/>
        <property name="StateReason" type="i" access="read"/>
        <property name="Direction" type="i" access="read"/>
        <property name="Number" type="s" access="read"/>
        <property name="AudioPort" type="s" access="read"/>
        <property name="Multiparty" type="b" access="read"/>
      </interface>
    </node>"""

    IMEI = "864215041234567"
    MM_ROOT = "/org/freedesktop/ModemManager1"
    MODEM_PATH = "/org/freedesktop/ModemManager1/Modem/0"
    VOICE_IFACE = "org.freedesktop.ModemManager1.Modem.Voice"

    class MockModemManager:
        def __init__(self, bus_addr: str):
            self.bus_addr = bus_addr
            self.ctx = GLib.MainContext.new()
            self.loop = GLib.MainLoop.new(self.ctx, False)
            self.ready = threading.Event()
            self.conn = None
            self.calls = {}
            self.call_regs = {}
            self.voice_available = True
            self.accepted = []
            self.hangups = []
            self.objmgr_info = Gio.DBusNodeInfo.new_for_xml(OBJMGR_XML)
            self.modem_info = Gio.DBusNodeInfo.new_for_xml(MODEM_XML)
            self.call_info = Gio.DBusNodeInfo.new_for_xml(CALL_XML)
            self.thread = threading.Thread(target=self._run, daemon=True)
            self.thread.start()
            assert self.ready.wait(timeout=5.0), "MockModemManager failed to register on D-Bus"

        def _modem_ifaces_dict(self):
            interfaces = {
                "org.freedesktop.ModemManager1.Modem": {
                    "Sim": GLib.Variant("o", "/org/freedesktop/ModemManager1/SIM/0"),
                    "State": GLib.Variant("i", 8),
                    "StateFailedReason": GLib.Variant("u", 0),
                    "Manufacturer": GLib.Variant("s", "MockMfg"),
                    "Model": GLib.Variant("s", "MockModem"),
                    "Revision": GLib.Variant("s", "1.0"),
                    "EquipmentIdentifier": GLib.Variant("s", IMEI),
                    "OwnNumbers": GLib.Variant("as", ["+15550000000"]),
                    "SignalQuality": GLib.Variant("(ub)", (85, True)),
                },
                "org.freedesktop.ModemManager1.Modem.Modem3gpp": {
                    "OperatorName": GLib.Variant("s", "MockNet"),
                },
                VOICE_IFACE: {
                    "Calls": GLib.Variant("ao", list(self.calls.keys())),
                },
                "org.freedesktop.ModemManager1.Modem.Messaging": {
                    "Messages": GLib.Variant("ao", []),
                },
            }
            if not self.voice_available:
                del interfaces[VOICE_IFACE]
            return interfaces

        def _call_props_dict(self, cdata):
            return {
                "State": GLib.Variant("i", cdata["state"]),
                "StateReason": GLib.Variant("i", cdata["reason"]),
                "Direction": GLib.Variant("i", cdata["dir"]),
                "Number": GLib.Variant("s", cdata["number"]),
                "AudioPort": GLib.Variant("s", ""),
                "Multiparty": GLib.Variant("b", False),
            }

        def _on_objmgr_call(self, conn, sender, path, iface, method, params, inv):
            if method == "GetManagedObjects":
                managed = {MODEM_PATH: self._modem_ifaces_dict()}
                inv.return_value(GLib.Variant("(a{oa{sa{sv}}})", (managed,)))

        def _on_modem_call(self, conn, sender, path, iface, method, params, inv):
            if iface == "org.freedesktop.ModemManager1.Modem.Voice":
                if method == "ListCalls":
                    inv.return_value(GLib.Variant("(ao)", (list(self.calls.keys()),)))
                elif method == "DeleteCall":
                    cpath = params.unpack()[0]
                    self.calls.pop(cpath, None)
                    inv.return_value(None)
                else:
                    inv.return_value(None)
            elif iface == "org.freedesktop.ModemManager1.Modem.Messaging":
                if method == "List":
                    inv.return_value(GLib.Variant("(ao)", ([],)))
                else:
                    inv.return_value(None)

        def _on_modem_get(self, conn, sender, path, iface, prop):
            return self._modem_ifaces_dict().get(iface, {}).get(prop)

        def _on_call_method(self, conn, sender, path, iface, method, params, inv):
            cdata = self.calls.get(path)
            if method == "Accept":
                self.accepted.append(path)
                if cdata:
                    old = cdata["state"]
                    cdata["state"] = 4  # ACTIVE
                    conn.emit_signal(
                        None, path, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                        GLib.Variant("(sa{sv}as)", (
                            "org.freedesktop.ModemManager1.Call",
                            {"State": GLib.Variant("i", 4)},
                            [],
                        )),
                    )
                    conn.emit_signal(
                        None, path, "org.freedesktop.ModemManager1.Call", "StateChanged",
                        GLib.Variant("(iiu)", (old, 4, 0)),
                    )
                inv.return_value(None)
            elif method == "Hangup":
                self.hangups.append(path)
                if cdata and cdata["state"] != 7:
                    old = cdata["state"]
                    cdata["state"] = 7  # TERMINATED
                    cdata["reason"] = 2
                    conn.emit_signal(
                        None, path, "org.freedesktop.ModemManager1.Call", "StateChanged",
                        GLib.Variant("(iiu)", (old, 7, 2)),
                    )
                inv.return_value(None)
            else:
                inv.return_value(None)

        def _on_call_get(self, conn, sender, path, iface, prop):
            cdata = self.calls.get(path)
            if not cdata:
                return None
            return self._call_props_dict(cdata).get(prop)

        def _run(self):
            self.ctx.push_thread_default()
            flags = (Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
                     Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION)
            self.conn = Gio.DBusConnection.new_for_address_sync(self.bus_addr, flags, None, None)
            self.conn.register_object(
                MM_ROOT, self.objmgr_info.interfaces[0],
                self._on_objmgr_call, None, None,
            )
            for iface in self.modem_info.interfaces:
                self.conn.register_object(
                    MODEM_PATH, iface,
                    self._on_modem_call, self._on_modem_get, None,
                )
            res = self.conn.call_sync(
                "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                "RequestName", GLib.Variant("(su)", ("org.freedesktop.ModemManager1", 0)),
                GLib.VariantType("(u)"), Gio.DBusCallFlags.NONE, -1, None,
            )
            assert res.unpack()[0] == 1, f"Failed to own ModemManager1 bus name: {res}"
            self.ready.set()
            self.loop.run()
            self.ctx.pop_thread_default()

        def _invoke(self, fn):
            done = threading.Event()
            err_box = []

            def wrapper():
                try:
                    fn()
                except Exception as exc:
                    err_box.append(exc)
                finally:
                    done.set()
                return False

            self.ctx.invoke_full(GLib.PRIORITY_DEFAULT, wrapper)
            assert done.wait(timeout=5.0)
            if err_box:
                raise err_box[0]

        def add_incoming_call(self, cpath: str, number: str):
            def _do():
                cdata = {"state": 3, "reason": 0, "dir": 1, "number": number}
                self.calls[cpath] = cdata
                reg = self.conn.register_object(
                    cpath, self.call_info.interfaces[0],
                    self._on_call_method, self._on_call_get, None,
                )
                self.call_regs[cpath] = reg
                self.conn.emit_signal(
                    None, MODEM_PATH, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                    GLib.Variant("(sa{sv}as)", (
                        "org.freedesktop.ModemManager1.Modem.Voice",
                        {"Calls": GLib.Variant("ao", list(self.calls.keys()))},
                        [],
                    )),
                )
                self.conn.emit_signal(
                    None, MODEM_PATH, "org.freedesktop.ModemManager1.Modem.Voice",
                    "CallAdded", GLib.Variant("(o)", (cpath,)),
                )
            self._invoke(_do)

        def set_voice_available(self, available):
            def _do():
                self.voice_available = available
                if available:
                    name = "InterfacesAdded"
                    payload = GLib.Variant("(oa{sa{sv}})", (
                        MODEM_PATH, {VOICE_IFACE: self._modem_ifaces_dict()[VOICE_IFACE]},
                    ))
                else:
                    name = "InterfacesRemoved"
                    payload = GLib.Variant("(oas)", (MODEM_PATH, [VOICE_IFACE]))
                self.conn.emit_signal(None, MM_ROOT, "org.freedesktop.DBus.ObjectManager",
                                      name, payload)
            self._invoke(_do)

        def set_call_number(self, cpath: str, number: str, emit_signal: bool = True):
            def _do():
                cdata = self.calls[cpath]
                cdata["number"] = number
                if emit_signal:
                    self.conn.emit_signal(
                        None, cpath, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                        GLib.Variant("(sa{sv}as)", (
                            "org.freedesktop.ModemManager1.Call",
                            {"Number": GLib.Variant("s", number)},
                            [],
                        )),
                    )
            self._invoke(_do)

        def terminate_call(self, cpath: str):
            def _do():
                cdata = self.calls.get(cpath)
                if cdata and cdata["state"] != 7:
                    old = cdata["state"]
                    cdata["state"] = 7
                    cdata["reason"] = 2
                    self.conn.emit_signal(
                        None, cpath, "org.freedesktop.ModemManager1.Call", "StateChanged",
                        GLib.Variant("(iiu)", (old, 7, 2)),
                    )
                self.calls.pop(cpath, None)
                self.conn.emit_signal(
                    None, MODEM_PATH, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                    GLib.Variant("(sa{sv}as)", (
                        "org.freedesktop.ModemManager1.Modem.Voice",
                        {"Calls": GLib.Variant("ao", list(self.calls.keys()))},
                        [],
                    )),
                )
                self.conn.emit_signal(
                    None, MODEM_PATH, "org.freedesktop.ModemManager1.Modem.Voice",
                    "CallDeleted", GLib.Variant("(o)", (cpath,)),
                )
                reg = self.call_regs.pop(cpath, None)
                if reg:
                    self.conn.unregister_object(reg)
            self._invoke(_do)

        def close(self):
            try:
                self._invoke(self.loop.quit)
            except Exception:
                pass
            self.thread.join(timeout=2.0)
            if self.conn:
                self.conn.close_sync(None)

    with tempfile.TemporaryDirectory() as tmpdir:
        bus_sock = os.path.join(tmpdir, "mm-bus.sock")
        bus_cfg = os.path.join(tmpdir, "mm-bus.conf")
        with open(bus_cfg, "w") as f:
            f.write(
                '<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN" '
                '"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">\n'
                "<busconfig>\n"
                "  <type>system</type>\n"
                f"  <listen>unix:path={bus_sock}</listen>\n"
                "  <auth>EXTERNAL</auth>\n"
                '  <policy context="default">\n'
                '    <allow send_destination="*" eavesdrop="true"/>\n'
                '    <allow eavesdrop="true"/>\n'
                '    <allow own="*"/>\n'
                "  </policy>\n"
                "</busconfig>\n"
            )

        dbus_proc = subprocess.Popen(["dbus-daemon", f"--config-file={bus_cfg}", "--nofork"])
        mock = None
        phone = MiniSipEndpoint(find_free_udp_port())
        phone.manual_invite_answer = True
        sip_port = find_free_udp_port()
        process = None
        logs = []
        drain = None

        try:
            for _ in range(50):
                if os.path.exists(bus_sock):
                    break
                time.sleep(0.02)
            assert os.path.exists(bus_sock), "private dbus-daemon socket did not appear"
            bus_addr = f"unix:path={bus_sock}"
            mock = MockModemManager(bus_addr)

            env = dict(os.environ, DBUS_SYSTEM_BUS_ADDRESS=bus_addr)
            process, logs, drain = start_logged_process([
                bin_path, "--modem-backend", "mm", "--modem", "0",
                "--audio-backend", "alsa", "--audio-in", "null", "--audio-out", "null",
                "--sip-listen", f"127.0.0.1:{sip_port}",
                "--sip-peer", f"sip:phone@127.0.0.1:{phone.port}",
                "--no-wait-caller-id",
                "--log-level", "debug",
            ], env=env)

            deadline = time.monotonic() + 5.0
            while not any("bridge running" in ln for ln in logs):
                if process.poll() is not None or time.monotonic() >= deadline:
                    raise AssertionError(f"MM mock bridge failed to start:\n{''.join(logs)}")
                time.sleep(0.02)

            sdp = (
                "v=0\r\n"
                f"o=uas 555 555 IN {phone.sdp_family} {phone.ip}\r\n"
                "s=test\r\n"
                f"c=IN {phone.sdp_family} {phone.ip}\r\n"
                "t=0 0\r\n"
                f"m=audio {phone.rtp_port} RTP/AVP 0 101\r\n"
                "a=rtpmap:0 PCMU/8000\r\n"
                "a=rtpmap:101 telephone-event/8000\r\n"
                "a=fmtp:101 0-15\r\n"
                "a=sendrecv\r\n"
            )

            def parse_tag(hdr_val: str) -> str:
                m = re.search(r"tag=([^;\s]+)", hdr_val)
                return m.group(1) if m else ""

            def parse_cseq(hdr_val: str) -> tuple[int, str]:
                parts = hdr_val.strip().split(None, 1)
                return int(parts[0]), parts[1] if len(parts) > 1 else ""

            # Case 1: Known number -> default From host is IMEI
            c1 = "/org/freedesktop/ModemManager1/Call/1"
            phone.clear_messages()
            mock.add_incoming_call(c1, "+18005550199")
            inv1 = phone.wait_for(lambda p: p["first"].startswith("INVITE "))
            assert f"<sip:+18005550199@{IMEI}>" in inv1["headers"]["from"], inv1
            phone._send_reply(inv1, 486, "Busy Here")
            deadline = time.monotonic() + 3.0
            while c1 not in mock.hangups and time.monotonic() < deadline:
                time.sleep(0.02)
            mock.terminate_call(c1)
            deadline = time.monotonic() + 3.0
            while not any(f"id='{c1}'" in ln and "state=terminated" in ln for ln in logs):
                assert time.monotonic() < deadline, "".join(logs)
                time.sleep(0.02)

            # Case 2: Empty number -> early-dialog UPDATE via PropertiesChanged
            c2 = "/org/freedesktop/ModemManager1/Call/2"
            phone.clear_messages()
            phone.received_byes.clear()
            mock.add_incoming_call(c2, "")
            inv2 = phone.wait_for(lambda p: p["first"].startswith("INVITE "))
            assert "<sip:gsm2sip@" in inv2["headers"]["from"], inv2
            cid2 = inv2["headers"]["call-id"]
            ftag2 = parse_tag(inv2["headers"]["from"])
            inv2_cseq, _ = parse_cseq(inv2["headers"]["cseq"])
            phone._send_reply(inv2, 180, "Ringing",
                              extra_hdrs="Allow: INVITE, ACK, BYE, CANCEL, UPDATE\r\n")
            time.sleep(0.05)

            mock.set_call_number(c2, "+18005550201", emit_signal=True)
            upd2 = phone.wait_for(lambda p: p["first"].startswith("UPDATE ")
                                  and p["headers"].get("call-id") == cid2)
            upd2_cseq, _ = parse_cseq(upd2["headers"]["cseq"])
            assert upd2_cseq > inv2_cseq, (upd2_cseq, inv2_cseq)
            assert parse_tag(upd2["headers"]["from"]) == ftag2, upd2["headers"]
            assert parse_tag(upd2["headers"]["to"]) == "uas123", upd2["headers"]
            assert f"<sip:+18005550201@{IMEI}>" in upd2["headers"]["from"], upd2["headers"]
            assert f"<sip:+18005550201@{IMEI}>" in upd2["headers"].get("p-asserted-identity", ""), upd2["headers"]
            assert f"<sip:+18005550201@{IMEI}>" in upd2["headers"].get("remote-party-id", ""), upd2["headers"]
            phone._send_reply(upd2, 200, "OK")

            phone._send_reply(inv2, 200, "OK", body=sdp,
                              extra_hdrs="Content-Type: application/sdp\r\n")
            phone.wait_for(lambda p: p["first"].startswith("ACK ")
                           and p["headers"].get("call-id") == cid2)
            mock.terminate_call(c2)
            bye2 = phone.wait_for(lambda p: p["first"].startswith("BYE ")
                                  and p["headers"].get("call-id") == cid2)
            bye2_cseq, _ = parse_cseq(bye2["headers"]["cseq"])
            assert bye2_cseq > upd2_cseq, f"Expected BYE CSeq > UPDATE CSeq: {bye2_cseq} <= {upd2_cseq}"
            deadline = time.monotonic() + 3.0
            while not any(f"id='{c2}'" in ln and "state=terminated" in ln for ln in logs):
                assert time.monotonic() < deadline, "".join(logs)
                time.sleep(0.02)

            # Case 3: Empty number -> confirmed-dialog re-INVITE via Properties.Get poll (no signal)
            c3 = "/org/freedesktop/ModemManager1/Call/3"
            phone.clear_messages()
            phone.received_byes.clear()
            mock.add_incoming_call(c3, "")
            inv3 = phone.wait_for(lambda p: p["first"].startswith("INVITE "))
            cid3 = inv3["headers"]["call-id"]
            ftag3 = parse_tag(inv3["headers"]["from"])
            inv3_cseq, _ = parse_cseq(inv3["headers"]["cseq"])
            phone._send_reply(inv3, 180, "Ringing",
                              extra_hdrs="Allow: INVITE, ACK, BYE, CANCEL\r\n")
            phone._send_reply(inv3, 200, "OK", body=sdp,
                              extra_hdrs="Allow: INVITE, ACK, BYE, CANCEL\r\nContent-Type: application/sdp\r\n")
            phone.wait_for(lambda p: p["first"].startswith("ACK ")
                           and p["headers"].get("call-id") == cid3)

            mock.set_call_number(c3, "+18005550202", emit_signal=False)
            reinv3 = phone.wait_for(lambda p: p["first"].startswith("INVITE ")
                                    and p["headers"].get("call-id") == cid3)
            reinv3_cseq, _ = parse_cseq(reinv3["headers"]["cseq"])
            assert reinv3_cseq > inv3_cseq, (reinv3_cseq, inv3_cseq)
            assert parse_tag(reinv3["headers"]["from"]) == ftag3, reinv3["headers"]
            assert parse_tag(reinv3["headers"]["to"]) == "uas123", reinv3["headers"]
            assert f"<sip:+18005550202@{IMEI}>" in reinv3["headers"]["from"], reinv3["headers"]
            assert f"<sip:+18005550202@{IMEI}>" in reinv3["headers"].get("p-asserted-identity", ""), reinv3["headers"]
            assert f"<sip:+18005550202@{IMEI}>" in reinv3["headers"].get("remote-party-id", ""), reinv3["headers"]
            assert "m=audio " in reinv3["body"], reinv3["body"]
            phone._send_reply(reinv3, 200, "OK", body=sdp,
                              extra_hdrs="Content-Type: application/sdp\r\n")
            ack3 = phone.wait_for(lambda p: p["first"].startswith("ACK ")
                                  and p["headers"].get("call-id") == cid3)
            ack3_cseq, _ = parse_cseq(ack3["headers"]["cseq"])
            assert ack3_cseq == reinv3_cseq, (ack3_cseq, reinv3_cseq)
            mock.terminate_call(c3)
            bye3 = phone.wait_for(lambda p: p["first"].startswith("BYE ")
                                  and p["headers"].get("call-id") == cid3)
            bye3_cseq, _ = parse_cseq(bye3["headers"]["cseq"])
            assert bye3_cseq > reinv3_cseq, (bye3_cseq, reinv3_cseq)
            deadline = time.monotonic() + 3.0
            while not any(f"id='{c3}'" in ln and "state=terminated" in ln for ln in logs):
                assert time.monotonic() < deadline, "".join(logs)
                time.sleep(0.02)

            # Case 4: Early UPDATE rejected with 405 -> fallback to re-INVITE after 200 OK
            c4 = "/org/freedesktop/ModemManager1/Call/4"
            phone.clear_messages()
            phone.received_byes.clear()
            mock.add_incoming_call(c4, "")
            inv4 = phone.wait_for(lambda p: p["first"].startswith("INVITE "))
            cid4 = inv4["headers"]["call-id"]
            phone._send_reply(inv4, 180, "Ringing")
            time.sleep(0.05)

            mock.set_call_number(c4, "+18005550203", emit_signal=True)
            upd4 = phone.wait_for(lambda p: p["first"].startswith("UPDATE ")
                                  and p["headers"].get("call-id") == cid4)
            upd4_cseq, _ = parse_cseq(upd4["headers"]["cseq"])
            phone._send_reply(upd4, 405, "Method Not Allowed")
            time.sleep(0.05)

            phone._send_reply(inv4, 200, "OK", body=sdp,
                              extra_hdrs="Content-Type: application/sdp\r\n")
            phone.wait_for(lambda p: p["first"].startswith("ACK ")
                           and p["headers"].get("call-id") == cid4)
            reinv4 = phone.wait_for(lambda p: p["first"].startswith("INVITE ")
                                    and p["headers"].get("call-id") == cid4)
            reinv4_cseq, _ = parse_cseq(reinv4["headers"]["cseq"])
            assert reinv4_cseq > upd4_cseq, (reinv4_cseq, upd4_cseq)
            assert f"<sip:+18005550203@{IMEI}>" in reinv4["headers"]["from"], reinv4["headers"]
            phone._send_reply(reinv4, 200, "OK", body=sdp,
                              extra_hdrs="Content-Type: application/sdp\r\n")
            ack4 = phone.wait_for(lambda p: p["first"].startswith("ACK ")
                                  and p["headers"].get("call-id") == cid4)
            assert parse_cseq(ack4["headers"]["cseq"])[0] == reinv4_cseq
            mock.terminate_call(c4)
            phone.wait_for(lambda p: p["first"].startswith("BYE ")
                           and p["headers"].get("call-id") == cid4)

            # ModemManager can remove Voice while keeping the modem and Messaging.
            for call_index in (5, 6):
                cpath = f"/org/freedesktop/ModemManager1/Call/{call_index}"
                phone.clear_messages()
                mock.add_incoming_call(cpath, "+18005550204")
                invite = phone.wait_for(lambda p: p["first"].startswith("INVITE "))
                cid = invite["headers"]["call-id"]
                phone._send_reply(invite, 200, "OK", body=sdp,
                                  extra_hdrs="Content-Type: application/sdp\r\n")
                phone.wait_for(lambda p: p["first"].startswith("ACK ")
                               and p["headers"].get("call-id") == cid)
                if call_index == 5:
                    mock.set_voice_available(False)
                else:
                    mock.terminate_call(cpath)
                phone.wait_for(lambda p: p["first"].startswith("BYE ")
                               and p["headers"].get("call-id") == cid)
                if call_index == 5:
                    cid = phone.send_invite(sip_port, "+18005550205")
                    phone.wait_for(lambda p: p["first"].startswith("SIP/2.0 503 ")
                                   and p["headers"].get("call-id") == cid)
                    mock.terminate_call(cpath)
                    mock.set_voice_available(True)

            process.send_signal(signal.SIGINT)
            assert process.wait(timeout=5) == 0
            print("  -> PASS (IMEI From host, UPDATE/re-INVITE, and Voice interface removal/recovery)")
        except Exception:
            print("=== gsm2sip output on failure ===")
            print("".join(logs))
            raise
        finally:
            if process and process.poll() is None:
                process.kill()
                process.wait()
            if drain:
                drain.join(timeout=2)
            phone.close()
            if mock:
                mock.close()
            if dbus_proc.poll() is None:
                dbus_proc.terminate()
                dbus_proc.wait(timeout=3)


def run_caller_id_wait_test(bin_path):
    print("Testing caller ID waiting (enabled by default) over ModemManager and Serial AT...")
    if not shutil.which("dbus-daemon"):
        print("Skipping ModemManager portion of caller ID wait test (dbus-daemon unavailable)")
    else:
        try:
            from gi.repository import Gio, GLib
        except Exception as exc:
            print(f"Skipping ModemManager portion of caller ID wait test ({exc})")
        else:
            OBJMGR_XML = """
            <node>
              <interface name="org.freedesktop.DBus.ObjectManager">
                <method name="GetManagedObjects">
                  <arg type="a{oa{sa{sv}}}" name="object_paths_interfaces_and_properties" direction="out"/>
                </method>
                <signal name="InterfacesAdded">
                  <arg type="o" name="object_path"/>
                  <arg type="a{sa{sv}}" name="interfaces_and_properties"/>
                </signal>
                <signal name="InterfacesRemoved">
                  <arg type="o" name="object_path"/>
                  <arg type="as" name="interfaces"/>
                </signal>
              </interface>
            </node>"""

            MODEM_XML = """
            <node>
              <interface name="org.freedesktop.ModemManager1.Modem">
                <property name="Sim" type="o" access="read"/>
                <property name="State" type="i" access="read"/>
                <property name="StateFailedReason" type="u" access="read"/>
                <property name="Manufacturer" type="s" access="read"/>
                <property name="Model" type="s" access="read"/>
                <property name="Revision" type="s" access="read"/>
                <property name="EquipmentIdentifier" type="s" access="read"/>
                <property name="OwnNumbers" type="as" access="read"/>
                <property name="SignalQuality" type="(ub)" access="read"/>
              </interface>
              <interface name="org.freedesktop.ModemManager1.Modem.Modem3gpp">
                <property name="OperatorName" type="s" access="read"/>
              </interface>
              <interface name="org.freedesktop.ModemManager1.Modem.Voice">
                <method name="ListCalls">
                  <arg type="ao" name="result" direction="out"/>
                </method>
                <method name="CreateCall">
                  <arg type="a{sv}" name="properties" direction="in"/>
                  <arg type="o" name="path" direction="out"/>
                </method>
                <method name="DeleteCall">
                  <arg type="o" name="path" direction="in"/>
                </method>
                <signal name="CallAdded">
                  <arg type="o" name="path"/>
                </signal>
                <signal name="CallDeleted">
                  <arg type="o" name="path"/>
                </signal>
                <property name="Calls" type="ao" access="read"/>
              </interface>
              <interface name="org.freedesktop.ModemManager1.Modem.Messaging">
                <method name="List">
                  <arg type="ao" name="result" direction="out"/>
                </method>
                <method name="Create">
                  <arg type="a{sv}" name="properties" direction="in"/>
                  <arg type="o" name="path" direction="out"/>
                </method>
                <method name="Delete">
                  <arg type="o" name="path" direction="in"/>
                </method>
                <signal name="Added">
                  <arg type="o" name="path"/>
                  <arg type="b" name="received"/>
                </signal>
                <signal name="Deleted">
                  <arg type="o" name="path"/>
                </signal>
                <property name="Messages" type="ao" access="read"/>
              </interface>
            </node>"""

            CALL_XML = """
            <node>
              <interface name="org.freedesktop.ModemManager1.Call">
                <method name="Start"/>
                <method name="Accept"/>
                <method name="Hangup"/>
                <method name="SendDtmf">
                  <arg type="s" name="dtmf" direction="in"/>
                </method>
                <signal name="StateChanged">
                  <arg type="i" name="old"/>
                  <arg type="i" name="new"/>
                  <arg type="u" name="reason"/>
                </signal>
                <signal name="DtmfReceived">
                  <arg type="s" name="dtmf"/>
                </signal>
                <property name="State" type="i" access="read"/>
                <property name="StateReason" type="i" access="read"/>
                <property name="Direction" type="i" access="read"/>
                <property name="Number" type="s" access="read"/>
                <property name="AudioPort" type="s" access="read"/>
                <property name="Multiparty" type="b" access="read"/>
              </interface>
            </node>"""

            SMS_XML = """
            <node>
              <interface name="org.freedesktop.ModemManager1.Sms">
                <method name="Send"/>
                <method name="Store">
                  <arg type="u" name="storage" direction="in"/>
                </method>
                <property name="State" type="u" access="read"/>
                <property name="PduType" type="u" access="read"/>
                <property name="Number" type="s" access="read"/>
                <property name="Text" type="s" access="read"/>
                <property name="Data" type="ay" access="read"/>
                <property name="SMSC" type="s" access="read"/>
                <property name="Validity" type="(uv)" access="read"/>
                <property name="Class" type="i" access="read"/>
                <property name="TeleserviceId" type="u" access="read"/>
                <property name="ServiceCategory" type="u" access="read"/>
                <property name="DeliveryReportRequest" type="b" access="read"/>
                <property name="MessageReference" type="u" access="read"/>
                <property name="Timestamp" type="s" access="read"/>
                <property name="DischargeTimestamp" type="s" access="read"/>
                <property name="DeliveryState" type="u" access="read"/>
                <property name="Storage" type="u" access="read"/>
              </interface>
            </node>"""

            IMEI = "864215041234567"
            MM_ROOT = "/org/freedesktop/ModemManager1"
            MODEM_PATH = "/org/freedesktop/ModemManager1/Modem/0"

            class MockWaitMM:
                def __init__(self, bus_addr: str):
                    self.bus_addr = bus_addr
                    self.ctx = GLib.MainContext.new()
                    self.loop = GLib.MainLoop.new(self.ctx, False)
                    self.ready = threading.Event()
                    self.conn = None
                    self.calls = {}
                    self.call_regs = {}
                    self.messages = {}
                    self.sms_regs = {}
                    self.hangups = []
                    self.deleted_sms = []
                    self.objmgr_info = Gio.DBusNodeInfo.new_for_xml(OBJMGR_XML)
                    self.modem_info = Gio.DBusNodeInfo.new_for_xml(MODEM_XML)
                    self.call_info = Gio.DBusNodeInfo.new_for_xml(CALL_XML)
                    self.sms_info = Gio.DBusNodeInfo.new_for_xml(SMS_XML)
                    self.thread = threading.Thread(target=self._run, daemon=True)
                    self.thread.start()
                    assert self.ready.wait(timeout=5.0)

                def _modem_ifaces_dict(self):
                    return {
                        "org.freedesktop.ModemManager1.Modem": {
                            "Sim": GLib.Variant("o", "/org/freedesktop/ModemManager1/SIM/0"),
                            "State": GLib.Variant("i", 8),
                            "StateFailedReason": GLib.Variant("u", 0),
                            "Manufacturer": GLib.Variant("s", "MockMfg"),
                            "Model": GLib.Variant("s", "MockModem"),
                            "Revision": GLib.Variant("s", "1.0"),
                            "EquipmentIdentifier": GLib.Variant("s", IMEI),
                            "OwnNumbers": GLib.Variant("as", ["+15550000000"]),
                            "SignalQuality": GLib.Variant("(ub)", (85, True)),
                        },
                        "org.freedesktop.ModemManager1.Modem.Modem3gpp": {
                            "OperatorName": GLib.Variant("s", "MockNet"),
                        },
                        "org.freedesktop.ModemManager1.Modem.Voice": {
                            "Calls": GLib.Variant("ao", list(self.calls.keys())),
                        },
                        "org.freedesktop.ModemManager1.Modem.Messaging": {
                            "Messages": GLib.Variant("ao", list(self.messages.keys())),
                        },
                    }

                def _call_props_dict(self, cdata):
                    return {
                        "State": GLib.Variant("i", cdata["state"]),
                        "StateReason": GLib.Variant("i", cdata["reason"]),
                        "Direction": GLib.Variant("i", cdata["dir"]),
                        "Number": GLib.Variant("s", cdata["number"]),
                        "AudioPort": GLib.Variant("s", ""),
                        "Multiparty": GLib.Variant("b", False),
                    }

                def _sms_props_dict(self, sdata):
                    return {
                        "State": GLib.Variant("u", sdata["state"]),
                        "PduType": GLib.Variant("u", 1),
                        "Number": GLib.Variant("s", sdata["number"]),
                        "Text": GLib.Variant("s", sdata["text"]),
                        "Data": GLib.Variant("ay", b""),
                        "SMSC": GLib.Variant("s", ""),
                        "Validity": GLib.Variant("(uv)", (0, GLib.Variant("u", 0))),
                        "Class": GLib.Variant("i", -1),
                        "TeleserviceId": GLib.Variant("u", 0),
                        "ServiceCategory": GLib.Variant("u", 0),
                        "DeliveryReportRequest": GLib.Variant("b", False),
                        "MessageReference": GLib.Variant("u", 0),
                        "Timestamp": GLib.Variant("s", "2026-12-07T00:00:00Z"),
                        "DischargeTimestamp": GLib.Variant("s", ""),
                        "DeliveryState": GLib.Variant("u", 0),
                        "Storage": GLib.Variant("u", 1),
                    }

                def _on_objmgr_call(self, conn, sender, path, iface, method, params, inv):
                    if method == "GetManagedObjects":
                        managed = {MODEM_PATH: self._modem_ifaces_dict()}
                        inv.return_value(GLib.Variant("(a{oa{sa{sv}}})", (managed,)))

                def _on_modem_call(self, conn, sender, path, iface, method, params, inv):
                    if iface == "org.freedesktop.ModemManager1.Modem.Voice":
                        if method == "ListCalls":
                            inv.return_value(GLib.Variant("(ao)", (list(self.calls.keys()),)))
                        elif method == "DeleteCall":
                            cpath = params.unpack()[0]
                            self.calls.pop(cpath, None)
                            inv.return_value(None)
                        else:
                            inv.return_value(None)
                    elif iface == "org.freedesktop.ModemManager1.Modem.Messaging":
                        if method == "List":
                            inv.return_value(GLib.Variant("(ao)", (list(self.messages.keys()),)))
                        elif method == "Delete":
                            spath = params.unpack()[0]
                            self.deleted_sms.append(spath)
                            self.messages.pop(spath, None)
                            inv.return_value(None)
                        else:
                            inv.return_value(None)

                def _on_modem_get(self, conn, sender, path, iface, prop):
                    return self._modem_ifaces_dict().get(iface, {}).get(prop)

                def _on_call_method(self, conn, sender, path, iface, method, params, inv):
                    cdata = self.calls.get(path)
                    if method == "Hangup":
                        self.hangups.append(path)
                        if cdata and cdata["state"] != 7:
                            old = cdata["state"]
                            cdata["state"] = 7
                            cdata["reason"] = 2
                            conn.emit_signal(
                                None, path, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                                GLib.Variant("(sa{sv}as)", (
                                    "org.freedesktop.ModemManager1.Call",
                                    {"State": GLib.Variant("i", 7), "StateReason": GLib.Variant("i", 2)},
                                    [],
                                )),
                            )
                            conn.emit_signal(
                                None, path, "org.freedesktop.ModemManager1.Call", "StateChanged",
                                GLib.Variant("(iiu)", (old, 7, 2)),
                            )
                        inv.return_value(None)
                    else:
                        inv.return_value(None)

                def _on_call_get(self, conn, sender, path, iface, prop):
                    cdata = self.calls.get(path)
                    return self._call_props_dict(cdata).get(prop) if cdata else None

                def _on_sms_method(self, conn, sender, path, iface, method, params, inv):
                    inv.return_value(None)

                def _on_sms_get(self, conn, sender, path, iface, prop):
                    sdata = self.messages.get(path)
                    return self._sms_props_dict(sdata).get(prop) if sdata else None

                def _run(self):
                    self.ctx.push_thread_default()
                    flags = (Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
                             Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION)
                    self.conn = Gio.DBusConnection.new_for_address_sync(self.bus_addr, flags, None, None)
                    self.conn.register_object(
                        MM_ROOT, self.objmgr_info.interfaces[0],
                        self._on_objmgr_call, None, None,
                    )
                    for iface in self.modem_info.interfaces:
                        self.conn.register_object(
                            MODEM_PATH, iface,
                            self._on_modem_call, self._on_modem_get, None,
                        )
                    res = self.conn.call_sync(
                        "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                        "RequestName", GLib.Variant("(su)", ("org.freedesktop.ModemManager1", 0)),
                        GLib.VariantType("(u)"), Gio.DBusCallFlags.NONE, -1, None,
                    )
                    assert res.unpack()[0] == 1
                    self.ready.set()
                    self.loop.run()
                    self.ctx.pop_thread_default()

                def _invoke(self, fn):
                    done = threading.Event()
                    err_box = []

                    def wrapper():
                        try:
                            fn()
                        except Exception as exc:
                            err_box.append(exc)
                        finally:
                            done.set()
                        return False

                    self.ctx.invoke_full(GLib.PRIORITY_DEFAULT, wrapper)
                    assert done.wait(timeout=5.0)
                    if err_box:
                        raise err_box[0]

                def add_incoming_call(self, cpath: str, number: str):
                    def _do():
                        self.calls[cpath] = {"state": 3, "reason": 0, "dir": 1, "number": number}
                        self.call_regs[cpath] = self.conn.register_object(
                            cpath, self.call_info.interfaces[0],
                            self._on_call_method, self._on_call_get, None,
                        )
                        self.conn.emit_signal(
                            None, MODEM_PATH, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                            GLib.Variant("(sa{sv}as)", (
                                "org.freedesktop.ModemManager1.Modem.Voice",
                                {"Calls": GLib.Variant("ao", list(self.calls.keys()))},
                                [],
                            )),
                        )
                        self.conn.emit_signal(
                            None, MODEM_PATH, "org.freedesktop.ModemManager1.Modem.Voice",
                            "CallAdded", GLib.Variant("(o)", (cpath,)),
                        )
                    self._invoke(_do)

                def set_call_number(self, cpath: str, number: str, emit_signal: bool = True):
                    def _do():
                        self.calls[cpath]["number"] = number
                        if emit_signal:
                            self.conn.emit_signal(
                                None, cpath, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                                GLib.Variant("(sa{sv}as)", (
                                    "org.freedesktop.ModemManager1.Call",
                                    {"Number": GLib.Variant("s", number)},
                                    [],
                                )),
                            )
                    self._invoke(_do)

                def terminate_call(self, cpath: str):
                    def _do():
                        cdata = self.calls.get(cpath)
                        if cdata and cdata["state"] != 7:
                            old = cdata["state"]
                            cdata["state"] = 7
                            cdata["reason"] = 2
                            self.conn.emit_signal(
                                None, cpath, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                                GLib.Variant("(sa{sv}as)", (
                                    "org.freedesktop.ModemManager1.Call",
                                    {"State": GLib.Variant("i", 7), "StateReason": GLib.Variant("i", 2)},
                                    [],
                                )),
                            )
                            self.conn.emit_signal(
                                None, cpath, "org.freedesktop.ModemManager1.Call", "StateChanged",
                                GLib.Variant("(iiu)", (old, 7, 2)),
                            )
                        self.calls.pop(cpath, None)
                        self.conn.emit_signal(
                            None, MODEM_PATH, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                            GLib.Variant("(sa{sv}as)", (
                                "org.freedesktop.ModemManager1.Modem.Voice",
                                {"Calls": GLib.Variant("ao", list(self.calls.keys()))},
                                [],
                            )),
                        )
                        self.conn.emit_signal(
                            None, MODEM_PATH, "org.freedesktop.ModemManager1.Modem.Voice",
                            "CallDeleted", GLib.Variant("(o)", (cpath,)),
                        )
                        reg = self.call_regs.pop(cpath, None)
                        if reg:
                            self.conn.unregister_object(reg)
                    self._invoke(_do)

                def add_received_sms(self, spath: str, number: str, text: str):
                    def _do():
                        self.messages[spath] = {"state": 3, "number": number, "text": text}
                        self.sms_regs[spath] = self.conn.register_object(
                            spath, self.sms_info.interfaces[0],
                            self._on_sms_method, self._on_sms_get, None,
                        )
                        self.conn.emit_signal(
                            None, MODEM_PATH, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                            GLib.Variant("(sa{sv}as)", (
                                "org.freedesktop.ModemManager1.Modem.Messaging",
                                {"Messages": GLib.Variant("ao", list(self.messages.keys()))},
                                [],
                            )),
                        )
                        self.conn.emit_signal(
                            None, MODEM_PATH, "org.freedesktop.ModemManager1.Modem.Messaging",
                            "Added", GLib.Variant("(ob)", (spath, True)),
                        )
                    self._invoke(_do)

                def set_sms_number(self, spath: str, number: str, emit_signal: bool = True):
                    def _do():
                        self.messages[spath]["number"] = number
                        if emit_signal:
                            self.conn.emit_signal(
                                None, spath, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                                GLib.Variant("(sa{sv}as)", (
                                    "org.freedesktop.ModemManager1.Sms",
                                    {"Number": GLib.Variant("s", number)},
                                    [],
                                )),
                            )
                    self._invoke(_do)

                def close(self):
                    try:
                        self._invoke(self.loop.quit)
                    except Exception:
                        pass
                    self.thread.join(timeout=2.0)
                    if self.conn:
                        self.conn.close_sync(None)

            with tempfile.TemporaryDirectory() as tmpdir:
                bus_sock = os.path.join(tmpdir, "mm-wait.sock")
                bus_cfg = os.path.join(tmpdir, "mm-wait.conf")
                with open(bus_cfg, "w") as f:
                    f.write(
                        '<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN" '
                        '"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">\n'
                        "<busconfig>\n"
                        "  <type>system</type>\n"
                        f"  <listen>unix:path={bus_sock}</listen>\n"
                        "  <auth>EXTERNAL</auth>\n"
                        '  <policy context="default">\n'
                        '    <allow send_destination="*" eavesdrop="true"/>\n'
                        '    <allow eavesdrop="true"/>\n'
                        '    <allow own="*"/>\n'
                        "  </policy>\n"
                        "</busconfig>\n"
                    )

                dbus_proc = subprocess.Popen(["dbus-daemon", f"--config-file={bus_cfg}", "--nofork"])
                mock = None
                phone = MiniSipEndpoint(find_free_udp_port())
                phone.manual_invite_answer = True
                sip_port = find_free_udp_port()
                process = None
                logs = []
                drain = None

                try:
                    for _ in range(50):
                        if os.path.exists(bus_sock):
                            break
                        time.sleep(0.02)
                    bus_addr = f"unix:path={bus_sock}"
                    mock = MockWaitMM(bus_addr)

                    env = dict(os.environ, DBUS_SYSTEM_BUS_ADDRESS=bus_addr)
                    # Wait caller ID is enabled by default (do not pass --wait-caller-id)
                    process, logs, drain = start_logged_process([
                        bin_path, "--modem-backend", "mm", "--modem", "0",
                        "--audio-backend", "alsa", "--audio-in", "null", "--audio-out", "null",
                        "--sip-listen", f"127.0.0.1:{sip_port}",
                        "--sip-peer", f"sip:phone@127.0.0.1:{phone.port}",
                        "--wait-caller-id-timeout", "800",
                        "--delete-sms",
                        "--log-level", "debug",
                    ], env=env)

                    deadline = time.monotonic() + 5.0
                    while not any("bridge running" in ln for ln in logs):
                        if process.poll() is not None or time.monotonic() >= deadline:
                            raise AssertionError(f"MM wait bridge failed to start:\n{''.join(logs)}")
                        time.sleep(0.02)

                    # MM Case 1: Empty call number -> PropertiesChanged resolves caller ID before INVITE
                    c1 = "/org/freedesktop/ModemManager1/Call/1"
                    phone.clear_messages()
                    phone.received_invites.clear()
                    mock.add_incoming_call(c1, "")
                    time.sleep(0.25)
                    assert not phone.received_invites, f"INVITE sent prematurely while waiting: {phone.received_invites}"
                    mock.set_call_number(c1, "+18005550301", emit_signal=True)
                    inv1 = phone.wait_for(lambda p: p["first"].startswith("INVITE "))
                    assert f"<sip:+18005550301@{IMEI}>" in inv1["headers"]["from"], inv1["headers"]
                    assert "gsm2sip@" not in inv1["headers"]["from"], inv1["headers"]
                    phone._send_reply(inv1, 486, "Busy Here")
                    deadline = time.monotonic() + 3.0
                    while c1 not in mock.hangups and time.monotonic() < deadline:
                        time.sleep(0.02)
                    mock.terminate_call(c1)
                    deadline = time.monotonic() + 3.0
                    while not any(f"id='{c1}'" in ln and "state=terminated" in ln for ln in logs):
                        assert time.monotonic() < deadline, "".join(logs)
                        time.sleep(0.02)

                    # MM Case 2: Empty call number -> Properties.Get poll resolves caller ID (no signal)
                    c2 = "/org/freedesktop/ModemManager1/Call/2"
                    phone.clear_messages()
                    phone.received_invites.clear()
                    mock.add_incoming_call(c2, "")
                    time.sleep(0.25)
                    assert not phone.received_invites, f"INVITE sent prematurely while waiting: {phone.received_invites}"
                    mock.set_call_number(c2, "+18005550302", emit_signal=False)
                    inv2 = phone.wait_for(lambda p: p["first"].startswith("INVITE "))
                    assert f"<sip:+18005550302@{IMEI}>" in inv2["headers"]["from"], inv2["headers"]
                    phone._send_reply(inv2, 486, "Busy Here")
                    deadline = time.monotonic() + 3.0
                    while c2 not in mock.hangups and time.monotonic() < deadline:
                        time.sleep(0.02)
                    mock.terminate_call(c2)
                    deadline = time.monotonic() + 3.0
                    while not any(f"id='{c2}'" in ln and "state=terminated" in ln for ln in logs):
                        assert time.monotonic() < deadline, "".join(logs)
                        time.sleep(0.02)

                    # MM Case 3: Call ends before number arrives -> no INVITE, [ERR] logged
                    c3 = "/org/freedesktop/ModemManager1/Call/3"
                    phone.clear_messages()
                    phone.received_invites.clear()
                    log_start = len(logs)
                    mock.add_incoming_call(c3, "")
                    time.sleep(0.2)
                    mock.terminate_call(c3)
                    deadline = time.monotonic() + 3.0
                    while not any("[ERR]" in ln and "ended before caller ID" in ln for ln in logs[log_start:]):
                        assert time.monotonic() < deadline, "".join(logs[log_start:])
                        time.sleep(0.02)
                    assert not phone.received_invites, f"Expected no INVITE when caller ID missing: {phone.received_invites}"

                    # MM Case 4: Call times out waiting for caller ID -> no INVITE, [ERR] logged, Hangup called
                    c4 = "/org/freedesktop/ModemManager1/Call/4"
                    phone.clear_messages()
                    phone.received_invites.clear()
                    log_start = len(logs)
                    mock.add_incoming_call(c4, "")
                    deadline = time.monotonic() + 3.0
                    while not (c4 in mock.hangups and
                               any("[ERR]" in ln and "timed out waiting for caller ID" in ln
                                   for ln in logs[log_start:])):
                        assert time.monotonic() < deadline, "".join(logs[log_start:])
                        time.sleep(0.02)
                    mock.terminate_call(c4)
                    time.sleep(0.05)
                    assert not phone.received_invites, f"Expected no INVITE on caller ID timeout: {phone.received_invites}"

                    # MM Case 5: SMS arrives with empty Number, then resolved via poll/signal -> MESSAGE sent
                    s1 = "/org/freedesktop/ModemManager1/Sms/1"
                    phone.clear_messages()
                    phone.received_sip_messages.clear()
                    mock.add_received_sms(s1, "", "Deferred MM SMS")
                    time.sleep(0.2)
                    assert not phone.received_sip_messages, f"SMS sent prematurely without sender: {phone.received_sip_messages}"
                    mock.set_sms_number(s1, "+18005550303", emit_signal=False)
                    msg1 = phone.wait_for(lambda p: p["first"].startswith("MESSAGE ")
                                          and "Deferred MM SMS" in p["body"])
                    assert f"<sip:+18005550303@{IMEI}>" in msg1["headers"]["from"], msg1["headers"]
                    assert "gsm2sip@" not in msg1["headers"]["from"], msg1["headers"]

                    # MM Case 6: SMS arrives with permanently empty Number -> timeout, no MESSAGE, [ERR] logged
                    s2 = "/org/freedesktop/ModemManager1/Sms/2"
                    phone.clear_messages()
                    phone.received_sip_messages.clear()
                    log_start = len(logs)
                    mock.add_received_sms(s2, "", "Unknown sender MM SMS")
                    deadline = time.monotonic() + 3.0
                    while not any("[ERR]" in ln and "timed out waiting for sender number" in ln
                                   for ln in logs[log_start:]):
                        assert time.monotonic() < deadline, "".join(logs[log_start:])
                        time.sleep(0.02)
                    assert not phone.received_sip_messages, f"Expected no MESSAGE for empty sender SMS: {phone.received_sip_messages}"
                    assert s2 not in mock.deleted_sms
                    assert not any("GLib-GIO-WARNING" in ln for ln in logs), "".join(logs)

                    process.send_signal(signal.SIGINT)
                    assert process.wait(timeout=5) == 0
                    drain.join(timeout=2)
                    print("  -> PASS (MM caller ID wait: call signal/poll, early end, timeout, and SMS sender wait)")
                except Exception:
                    print("=== gsm2sip MM wait output on failure ===")
                    print("".join(logs))
                    raise
                finally:
                    if process and process.poll() is None:
                        process.kill()
                        process.wait()
                    if drain:
                        drain.join(timeout=2)
                    phone.close()
                    if mock:
                        mock.close()
                    if dbus_proc.poll() is None:
                        dbus_proc.terminate()
                        dbus_proc.wait(timeout=3)

    # Serial AT caller ID wait verification (default enabled, timeout=800ms)
    sim = AtModemSimulator()
    phone = MiniSipEndpoint(find_free_udp_port())
    phone.manual_invite_answer = True
    sip_port = find_free_udp_port()
    process, logs, drain = start_logged_process([
        bin_path, "--modem-backend", "serial", "--serial-port", sim.slave_path,
        "--audio-backend", "alsa", "--audio-in", "null", "--audio-out", "null",
        "--sip-listen", f"127.0.0.1:{sip_port}",
        "--sip-peer", f"sip:phone@127.0.0.1:{phone.port}",
        "--wait-caller-id-timeout", "800",
        "--delete-sms",
        "--log-level", "debug",
    ])
    try:
        sim.wait_cmd("AT+CSQ", timeout=8.0)
        deadline = time.monotonic() + 5.0
        while not any("bridge running" in ln for ln in logs):
            if process.poll() is not None or time.monotonic() >= deadline:
                raise AssertionError(f"Serial wait bridge failed to start:\n{''.join(logs)}")
            time.sleep(0.02)

        # Serial Case 1: Delayed +CLIP arriving > 250ms after RING
        phone.clear_messages()
        phone.received_invites.clear()
        log_start = len(logs)
        prior_chups = sim.commands.count("AT+CHUP")
        sim.call_dir = 1
        sim.call_num = ""
        sim.call_state = 4
        sim.write_urc("RING")
        time.sleep(0.25)
        assert not phone.received_invites, f"Serial INVITE sent prematurely before +CLIP: {phone.received_invites}"
        sim.write_urc(f'+CLIP: "{to_ucs2_hex("+18005550401")}",145')
        inv1 = phone.wait_for(lambda p: p["first"].startswith("INVITE "))
        assert "<sip:+18005550401@123456789012345>" in inv1["headers"]["from"], inv1["headers"]
        assert "gsm2sip@" not in inv1["headers"]["from"], inv1["headers"]
        sim.hangup_response = "ERROR"
        phone._send_reply(inv1, 486, "Busy Here")
        sim.wait_cmd("ATH", timeout=3.0)
        deadline = time.monotonic() + 3.0
        while not any("hangup failed for serial-" in ln for ln in logs[log_start:]):
            assert time.monotonic() < deadline, "".join(logs[log_start:])
            time.sleep(0.02)
        assert not any("modem call event:" in ln and "state=terminated" in ln
                       for ln in logs[log_start:])
        sim.hangup_response = "OK"
        sim.call_state = None
        sim.write_urc("NO CARRIER")
        deadline = time.monotonic() + 3.0
        while not (sim.commands.count("AT+CHUP") > prior_chups and
                   any("modem call event:" in ln and "state=terminated" in ln
                       for ln in logs[log_start:])):
            assert time.monotonic() < deadline, "".join(logs[log_start:])
            time.sleep(0.02)
        sim.call_state = None

        # Serial Case 2: A standalone empty +CLIP must forget the previous caller.
        phone.clear_messages()
        phone.received_invites.clear()
        log_start = len(logs)
        prior_chups = sim.commands.count("AT+CHUP")
        sim.call_dir = 1
        sim.call_num = ""
        sim.call_state = 4
        sim.write_urc('+CLIP: "",145')
        time.sleep(0.25)
        assert not phone.received_invites, f"Serial INVITE sent prematurely before CLCC: {phone.received_invites}"
        sim.call_num = to_ucs2_hex("+18005550402")
        inv2 = phone.wait_for(lambda p: p["first"].startswith("INVITE "))
        assert "<sip:+18005550402@123456789012345>" in inv2["headers"]["from"], inv2["headers"]
        phone._send_reply(inv2, 486, "Busy Here")
        deadline = time.monotonic() + 3.0
        while not (sim.commands.count("AT+CHUP") > prior_chups and
                   any("modem call event:" in ln and "state=terminated" in ln
                       for ln in logs[log_start:])):
            assert time.monotonic() < deadline, "".join(logs[log_start:])
            time.sleep(0.02)
        sim.call_state = None

        # Serial Case 3: RING + NO CARRIER with no caller ID -> no INVITE, [ERR] logged
        phone.clear_messages()
        phone.received_invites.clear()
        log_start = len(logs)
        sim.call_dir = 1
        sim.call_num = ""
        sim.call_state = 4
        sim.write_urc("RING")
        time.sleep(0.2)
        sim.call_state = None
        sim.write_urc("NO CARRIER")
        deadline = time.monotonic() + 3.0
        while not any("[ERR]" in ln and "ended before caller ID" in ln for ln in logs[log_start:]):
            assert time.monotonic() < deadline, "".join(logs[log_start:])
            time.sleep(0.02)
        assert not phone.received_invites, f"Expected no INVITE on RING+NO CARRIER without caller ID: {phone.received_invites}"

        # Serial Case 4: RING with no caller ID times out after 800ms -> no INVITE, [ERR] logged, AT+CHUP sent
        phone.clear_messages()
        phone.received_invites.clear()
        log_start = len(logs)
        prior_chups = sim.commands.count("AT+CHUP")
        sim.call_dir = 1
        sim.call_num = ""
        sim.call_state = 4
        sim.write_urc("RING")
        deadline = time.monotonic() + 3.0
        while not (sim.commands.count("AT+CHUP") > prior_chups and
                   any("[ERR]" in ln and "timed out waiting for caller ID" in ln
                       for ln in logs[log_start:])):
            assert time.monotonic() < deadline, "".join(logs[log_start:])
            time.sleep(0.02)
        assert not phone.received_invites, f"Expected no INVITE on Serial caller ID timeout: {phone.received_invites}"
        deadline = time.monotonic() + 3.0
        while not any("modem call event:" in ln and "state=terminated" in ln for ln in logs[log_start:]):
            assert time.monotonic() < deadline, "".join(logs[log_start:])
            time.sleep(0.02)

        # Serial Case 5: +CMT and +CMTI/+CMGR with empty sender -> no MESSAGE sent, [ERR] logged, no AT+CMGD
        phone.clear_messages()
        phone.received_sip_messages.clear()
        log_start = len(logs)
        sim.write_urc('+CMT: "","","26/12/07,00:00:00+00"')
        sim.write_urc(to_ucs2_hex("Missing sender CMT"))
        sim.stored_sms[9] = ("", "26/12/07,00:01:00+00", to_ucs2_hex("Missing sender CMGR"))
        sim.write_urc('+CMTI: "SM",9')
        deadline = time.monotonic() + 3.0
        while sum("[ERR]" in ln and "cannot retrieve sender number" in ln
                  for ln in logs[log_start:]) < 2:
            assert time.monotonic() < deadline, "".join(logs[log_start:])
            time.sleep(0.02)
        assert not phone.received_sip_messages, f"Expected no MESSAGE for empty sender SMS: {phone.received_sip_messages}"
        assert "AT+CMGD=9" not in sim.commands

        # A call can become active before the caller number becomes available.
        phone.clear_messages()
        phone.manual_invite_answer = False
        phone.auto_answer_invite = True
        log_start = len(logs)
        sim.call_dir = 1
        sim.call_num = ""
        sim.call_state = 4
        sim.write_urc("RING")
        deadline = time.monotonic() + 3.0
        while not any("has no caller ID yet" in ln for ln in logs[log_start:]):
            assert time.monotonic() < deadline, "".join(logs[log_start:])
            time.sleep(0.02)
        sim.call_num = to_ucs2_hex("+18005550403")
        sim.call_state = 0
        invite = phone.wait_for(lambda p: p["first"].startswith("INVITE "))
        assert "+18005550403@" in invite["headers"]["from"], invite
        phone.wait_for(lambda p: p["first"].startswith("ACK "))
        sim.call_state = None
        sim.write_urc("NO CARRIER")
        phone.wait_for(lambda p: p["first"].startswith("BYE "))
        assert not any("accepting GSM call" in ln for ln in logs[log_start:])

        # Stop while waiting for caller ID. The modem must receive a hangup.
        log_start = len(logs)
        prior_chups = sim.commands.count("AT+CHUP")
        sim.call_state = 4
        sim.call_num = ""
        sim.write_urc("RING")
        deadline = time.monotonic() + 3.0
        while not any("has no caller ID yet" in ln for ln in logs[log_start:]):
            assert time.monotonic() < deadline, "".join(logs[log_start:])
            time.sleep(0.02)
        process.send_signal(signal.SIGINT)
        assert process.wait(timeout=5) == 0
        drain.join(timeout=2)
        assert sim.commands.count("AT+CHUP") == prior_chups + 1, sim.commands
        print("  -> PASS (Serial caller ID, failed hangup, already-active call, and shutdown while ringing)")
    except Exception:
        print("=== gsm2sip Serial wait output on failure ===")
        print("".join(logs))
        raise
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()
        drain.join(timeout=2)
        phone.close()
        sim.close()


def run_serial_volte_quirks_test(bin_path: str):
    print("Testing Serial AT VoLTE/A7670C quirks (+CEREG, +CRING/+CLIP timing, +CLCC delays/duplicates/stat=6, SMS ASCII sender, registrar %2B & 403 logs)...")
    sim = AtModemSimulator()
    sim.creg_resp = "+CREG: 0,0"
    sim.cereg_resp = "+CEREG: 0,1"
    phone = MiniSipEndpoint(find_free_udp_port())
    phone.manual_invite_answer = True
    sip_port = find_free_udp_port()
    process, logs, drain = start_logged_process([
        bin_path, "--modem-backend", "serial", "--serial-port", sim.slave_path,
        "--audio-backend", "alsa", "--audio-in", "null", "--audio-out", "null",
        "--sip-listen", f"127.0.0.1:{sip_port}",
        "--sip-aor", f"sip:gsm2sip@127.0.0.1:{sip_port}",
        "--sip-peer", f"sip:phone@127.0.0.1:{phone.port}",
        "--delete-sms",
        "--log-level", "debug",
    ])
    try:
        sim.wait_cmd("AT+CSQ", timeout=8.0)
        deadline = time.monotonic() + 5.0
        while not any("bridge running:" in ln for ln in logs):
            if process.poll() is not None or time.monotonic() >= deadline:
                raise AssertionError(f"Bridge failed to start:\n{''.join(logs)}")
            time.sleep(0.02)

        assert any("bridge running:" in ln and "state=registered" in ln for ln in logs), "".join(logs)
        reg_lines = [ln for ln in logs if "modem state=registered" in ln and "backend=Serial-AT" in ln]
        assert len(reg_lines) == 1, f"Expected single initial registered emission, got {reg_lines}"
        assert "AT+CEREG?" in sim.commands, sim.commands

        # Unsolicited +CREG: 0 must not overwrite active +CEREG=1 registration
        sim.write_urc("+CREG: 0")
        time.sleep(0.15)
        assert not any("modem state=ready" in ln for ln in logs), "".join(logs)

        # Case 1: +CRING: VOICE + delayed +CLIP must NOT trigger AT+CLCC at 0ms,
        # and unsolicited +CLCC stat=6 must terminate call without NO CARRIER.
        phone.clear_messages()
        phone.received_invites.clear()
        cmd_start = len(sim.commands)
        log_start = len(logs)
        sim.call_dir = 1
        sim.call_num = "6505550102"
        sim.call_state = 4
        sim.write_urc("+CRING: VOICE")
        time.sleep(0.04)
        assert "AT+CLCC" not in sim.commands[cmd_start:], f"AT+CLCC fired too early: {sim.commands[cmd_start:]}"
        sim.write_urc('+CLIP: "6505550102",129')
        inv = phone.wait_for(lambda p: p["first"].startswith("INVITE "))
        assert "<sip:6505550102@123456789012345>" in inv["headers"]["from"], inv["headers"]
        phone._send_reply(inv, 180, "Ringing")
        time.sleep(0.05)

        sim.call_state = None
        sim.write_urc('+CLCC: 1,1,6,0,0,"6505550102",129,""')
        cancel = phone.wait_for(lambda p: p["first"].startswith("CANCEL "), timeout=3.0)
        phone._send_reply(cancel, 200, "OK")
        phone._send_reply(inv, 487, "Request Terminated")
        deadline = time.monotonic() + 3.0
        while not any("modem call event:" in ln and "state=terminated" in ln for ln in logs[log_start:]):
            assert time.monotonic() < deadline, "".join(logs[log_start:])
            time.sleep(0.02)
        sim.write_urc('+CLCC: 1,1,6,0,0,"6505550102",129,""')
        sim.write_urc("VOICE CALL: END")
        time.sleep(0.1)

        # Case 2: Outgoing VoLTE call where AT+CLCC is empty for >1s, then returns
        # duplicate +CLCC lines, then transitions via unsolicited +CLCC URCs.
        phone.clear_messages()
        log_start = len(logs)
        sim.clcc_override = []
        cid = phone.send_invite(sip_port, "+16505550102", to_user="gsm2sip")
        sim.wait_cmd("ATD+16505550102;", timeout=5.0)
        clcc_start = len(sim.commands)
        time.sleep(1.1)
        clcc_polls = [c for c in sim.commands[clcc_start:] if c == "AT+CLCC"]
        assert len(clcc_polls) >= 2, f"Expected >=2 AT+CLCC polls during setup grace, got {clcc_polls}"
        with phone.lock:
            unexpected_final = [
                p for p in phone.messages
                if p["headers"].get("call-id") == cid
                and p["first"].startswith("SIP/2.0 ")
                and not p["first"].startswith("SIP/2.0 1")
            ]
        assert not unexpected_final, f"Call disconnected prematurely during VoLTE setup: {unexpected_final}"

        sim.clcc_override = [
            '+CLCC: 1,0,2,0,0,"6505550102",129,""',
            '+CLCC: 1,0,3,0,0,"6505550102",129,""',
        ]
        deadline = time.monotonic() + 3.0
        while not any("state=ringing-out" in ln for ln in logs[log_start:]):
            assert time.monotonic() < deadline, "".join(logs[log_start:])
            time.sleep(0.02)

        sim.clcc_override = ['+CLCC: 1,0,0,0,0,"6505550102",129,""']
        sim.write_urc('+CLCC: 1,0,0,0,0,"6505550102",129,""')
        ok_pkt = phone.wait_for(
            lambda p: p["first"].startswith("SIP/2.0 200 ") and p["headers"].get("call-id") == cid,
            timeout=5.0,
        )
        phone.send_ack(sip_port, ok_pkt, "+16505550102")
        time.sleep(0.05)

        sim.clcc_override = None
        sim.call_state = None
        sim.write_urc('+CLCC: 1,0,6,0,0,"6505550102",129,""')
        bye_pkt = phone.wait_for(lambda p: p["first"].startswith("BYE "), timeout=3.0)
        assert bye_pkt["headers"].get("call-id") == cid

        # Case 3: Plain 8-digit ASCII SMS sender in UCS2 mode (+CMT & +CMTI/+CMGR)
        phone.received_sip_messages.clear()
        sim.write_urc('+CMT: "55501020","","26/12/07,04:15:00+00"')
        sim.write_urc(to_ucs2_hex("ASCII sender CMT"))
        m1 = phone.wait_for(lambda p: p["first"].startswith("MESSAGE ") and "ASCII sender CMT" in p["body"])
        assert m1["headers"].get("x-gsm-sender") == "55501020", m1["headers"]
        assert "<sip:55501020@123456789012345>" in m1["headers"]["from"], m1["headers"]

        sim.stored_sms[11] = ("55501021", "26/12/07,04:15:01+00", to_ucs2_hex("ASCII sender CMGR"))
        sim.write_urc('+CMTI: "SM",11')
        m2 = phone.wait_for(lambda p: p["first"].startswith("MESSAGE ") and "ASCII sender CMGR" in p["body"])
        assert m2["headers"].get("x-gsm-sender") == "55501021", m2["headers"]
        assert "<sip:55501021@123456789012345>" in m2["headers"]["from"], m2["headers"]

        process.send_signal(signal.SIGINT)
        assert process.wait(timeout=5) == 0
        drain.join(timeout=2)
    except Exception:
        print("=== gsm2sip VoLTE quirks output on failure ===")
        print("".join(logs))
        raise
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()
        drain.join(timeout=2)
        phone.close()
        sim.close()

    # Case 4: Registrar %2B percent-encoded username & logged 403 Registration Required
    sim2 = AtModemSimulator()
    phone2 = MiniSipEndpoint(find_free_udp_port())
    sip_port2 = find_free_udp_port()
    proc2, logs2, drain2 = start_logged_process([
        bin_path, "--modem-backend", "serial", "--serial-port", sim2.slave_path,
        "--audio-backend", "alsa", "--audio-in", "null", "--audio-out", "null",
        "--sip-listen", f"127.0.0.1:{sip_port2}",
        "--sip-aor", f"sip:gsm2sip@127.0.0.1:{sip_port2}",
        "--sip-account", "+16505550101",
        "--sip-account-ip", "127.0.0.1",
        "--log-level", "info",
    ])
    try:
        sim2.wait_cmd("AT+CSQ", timeout=8.0)
        deadline = time.monotonic() + 5.0
        while not any("bridge running:" in ln for ln in logs2):
            if proc2.poll() is not None or time.monotonic() >= deadline:
                raise AssertionError(f"Registrar process failed to start:\n{''.join(logs2)}")
            time.sleep(0.02)

        inv_cid = phone2.send_invite(sip_port2, "+16505550102")
        r_inv = phone2.wait_for(lambda p: p["headers"].get("call-id") == inv_cid)
        assert r_inv["first"].startswith("SIP/2.0 403 "), r_inv
        r_msg = phone2.send_message(sip_port2, "+16505550102", "Unregistered")
        assert r_msg["first"].startswith("SIP/2.0 403 "), r_msg

        deadline = time.monotonic() + 3.0
        while not (any("rejecting SIP INVITE" in ln and "403 Registration Required" in ln for ln in logs2) and
                   any("rejecting SIP MESSAGE" in ln and "403 Registration Required" in ln for ln in logs2)):
            assert time.monotonic() < deadline, "".join(logs2)
            time.sleep(0.02)

        contact = f"Contact: <sip:%2B16505550101@{phone2.host}:{phone2.port}>\r\n"
        reg_ok = phone2.send_register(sip_port2, "%2B16505550101", contact, "pct-reg", 1)
        assert reg_ok["first"].startswith("SIP/2.0 200 "), reg_ok

        sim2.write_urc('+CMT: "6505550102","","26/12/07,04:16:00+00"')
        sim2.write_urc(to_ucs2_hex("Registered via %2B"))
        delivered = phone2.wait_for(lambda p: p["first"].startswith("MESSAGE ") and "Registered via %2B" in p["body"])
        assert "<sip:6505550102@123456789012345>" in delivered["headers"]["from"], delivered["headers"]

        proc2.send_signal(signal.SIGINT)
        assert proc2.wait(timeout=5) == 0
        drain2.join(timeout=2)
        print("  -> PASS (VoLTE +CEREG, +CRING/+CLIP timing, +CLCC grace/duplicates/stat=6, ASCII sender, %2B & 403 logs)")
    except Exception:
        print("=== gsm2sip registrar %2B output on failure ===")
        print("".join(logs2))
        raise
    finally:
        if proc2.poll() is None:
            proc2.kill()
            proc2.wait()
        drain2.join(timeout=2)
        phone2.close()
        sim2.close()


def run_serial_sim_recovery_and_contention_test(bin_path: str):
    print("Testing Serial AT SIM recovery, stray-OK contention handling, and exclusive port lock...")

    # Case 1: Stray OK on AT+CPIN? followed 15ms later by +CPIN: READY (as seen with ModemManager contention)
    sim = AtModemSimulator()
    sim._stray_sent = False

    def _stray_then_ready(s):
        if not s._stray_sent:
            s._stray_sent = True
            s._reply(["OK"])

            def delayed():
                time.sleep(0.015)
                s._reply(["+CPIN: READY", "OK"])

            threading.Thread(target=delayed, daemon=True).start()
            return None
        return ["+CPIN: READY", "OK"]

    sim.cpin_responses = _stray_then_ready
    phone = MiniSipEndpoint(find_free_udp_port())
    sip_port = find_free_udp_port()
    proc, logs, drain = start_logged_process([
        bin_path, "--modem-backend", "serial", "--serial-port", sim.slave_path,
        "--audio-backend", "alsa", "--audio-in", "null", "--audio-out", "null",
        "--sip-listen", f"127.0.0.1:{sip_port}",
        "--sip-peer", f"sip:phone@127.0.0.1:{phone.port}",
        "--log-level", "debug",
    ])
    try:
        sim.wait_cmd("AT+CSQ", timeout=8.0)
        deadline = time.monotonic() + 5.0
        while not any("bridge running:" in ln for ln in logs):
            if proc.poll() is not None or time.monotonic() >= deadline:
                raise AssertionError(f"Case 1 bridge failed to start:\n{''.join(logs)}")
            time.sleep(0.02)

        assert any("bridge running:" in ln and "state=registered" in ln for ln in logs), "".join(logs)
        assert any("[WRN]" in ln and "sharing this serial port" in ln for ln in logs), "".join(logs)

        msg_resp = phone.send_message(sip_port, "+16505550102", "Out after stray OK")
        assert msg_resp["first"].startswith("SIP/2.0 200 "), msg_resp
        sim.wait_cmd("CMGS_BODY:", timeout=5.0)

        cid = phone.send_invite(sip_port, "+16505550102")
        sim.wait_cmd("ATD+16505550102;", timeout=5.0)
        sim.call_state = 0
        ok_pkt = phone.wait_for(lambda p: p["first"].startswith("SIP/2.0 200 ") and p["headers"].get("call-id") == cid)
        phone.send_ack(sip_port, ok_pkt, "+16505550102")
        bye_resp = phone.send_bye(sip_port, ok_pkt, "+16505550102")
        assert bye_resp["first"].startswith("SIP/2.0 200 "), bye_resp
        sim.wait_cmd("AT+CHUP", timeout=5.0)

        proc.send_signal(signal.SIGINT)
        assert proc.wait(timeout=5) == 0
        drain.join(timeout=2)
    except Exception:
        print("=== gsm2sip stray-OK output on failure ===")
        print("".join(logs))
        raise
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        drain.join(timeout=2)
        phone.close()
        sim.close()

    # Case 2 & 3: Startup with SIM not inserted -> delayed +CPIN: READY URC recovery ->
    # outgoing SMS/call succeed, and foreign +CLCK: 0 during AT+CLCC does not drop active call.
    sim2 = AtModemSimulator()
    sim2.sim_inserted = False
    sim2.cpin_responses = lambda s: ["+CPIN: READY", "OK"] if s.sim_inserted else ["+CME ERROR: SIM not inserted"]
    phone2 = MiniSipEndpoint(find_free_udp_port())
    sip_port2 = find_free_udp_port()
    proc2, logs2, drain2 = start_logged_process([
        bin_path, "--modem-backend", "serial", "--serial-port", sim2.slave_path,
        "--audio-backend", "alsa", "--audio-in", "null", "--audio-out", "null",
        "--sip-listen", f"127.0.0.1:{sip_port2}",
        "--sip-peer", f"sip:phone@127.0.0.1:{phone2.port}",
        "--log-level", "debug",
    ])
    try:
        deadline = time.monotonic() + 5.0
        while not any("bridge running:" in ln for ln in logs2):
            if proc2.poll() is not None or time.monotonic() >= deadline:
                raise AssertionError(f"Case 2 bridge failed to start:\n{''.join(logs2)}")
            time.sleep(0.02)
        assert any("bridge running:" in ln and "state=no-sim" in ln for ln in logs2), "".join(logs2)

        r_msg_fail = phone2.send_message(sip_port2, "+16505550102", "Before SIM")
        assert r_msg_fail["first"].startswith("SIP/2.0 503 "), r_msg_fail
        cid_fail = phone2.send_invite(sip_port2, "+16505550102")
        r_inv_fail = phone2.wait_for(lambda p: p["headers"].get("call-id") == cid_fail and not p["first"].startswith("SIP/2.0 1"))
        assert r_inv_fail["first"].startswith("SIP/2.0 503 "), r_inv_fail

        log_mark = len(logs2)
        cmd_mark = len(sim2.commands)
        sim2.sim_inserted = True
        sim2.write_urc("+CPIN: READY")

        deadline = time.monotonic() + 5.0
        while not any("modem state=registered" in ln for ln in logs2[log_mark:]):
            if proc2.poll() is not None or time.monotonic() >= deadline:
                raise AssertionError(f"Serial did not recover after +CPIN: READY:\n{''.join(logs2)}")
            time.sleep(0.02)
        assert "AT+CMGF=1" in sim2.commands[cmd_mark:], sim2.commands[cmd_mark:]
        assert "AT+CSQ" in sim2.commands[cmd_mark:], sim2.commands[cmd_mark:]

        r_msg_ok = phone2.send_message(sip_port2, "+16505550102", "After SIM ready")
        assert r_msg_ok["first"].startswith("SIP/2.0 200 "), r_msg_ok
        sim2.wait_cmd("CMGS_BODY:", timeout=5.0)

        phone2.clear_messages()
        sim2.clcc_override = ['+CLCK: 0']
        cid2 = phone2.send_invite(sip_port2, "+16505550102")
        sim2.wait_cmd("ATD+16505550102;", timeout=5.0)
        clcc_mark = len(sim2.commands)
        deadline = time.monotonic() + 3.0
        while sum(1 for c in sim2.commands[clcc_mark:] if c == "AT+CLCC") < 3:
            assert time.monotonic() < deadline, sim2.commands[clcc_mark:]
            time.sleep(0.02)
        with phone2.lock:
            early_fail = [
                p for p in phone2.messages
                if p["headers"].get("call-id") == cid2
                and p["first"].startswith("SIP/2.0 ")
                and not p["first"].startswith("SIP/2.0 1")
            ]
        assert not early_fail, f"Foreign +CLCK: 0 dropped call prematurely: {early_fail}"
        assert any("[WRN]" in ln and "sharing this serial port" in ln for ln in logs2), "".join(logs2)

        sim2.clcc_override = ['+CLCC: 1,0,0,0,0,"+16505550102",145']
        ok_pkt2 = phone2.wait_for(lambda p: p["first"].startswith("SIP/2.0 200 ") and p["headers"].get("call-id") == cid2)
        phone2.send_ack(sip_port2, ok_pkt2, "+16505550102")
        bye2 = phone2.send_bye(sip_port2, ok_pkt2, "+16505550102")
        assert bye2["first"].startswith("SIP/2.0 200 "), bye2
        sim2.wait_cmd("AT+CHUP", timeout=5.0)

        proc2.send_signal(signal.SIGINT)
        assert proc2.wait(timeout=5) == 0
        drain2.join(timeout=2)
    except Exception:
        print("=== gsm2sip SIM recovery output on failure ===")
        print("".join(logs2))
        raise
    finally:
        if proc2.poll() is None:
            proc2.kill()
            proc2.wait()
        drain2.join(timeout=2)
        phone2.close()
        sim2.close()

    # Case 4: flock rejects concurrent serial access cleanly
    sim3 = AtModemSimulator()
    lock_fd = os.open(sim3.slave_path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    try:
        fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        res = subprocess.run(
            [bin_path, "--probe-modem", "--modem-backend", "serial", "--serial-port", sim3.slave_path],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=5,
        )
        assert res.returncode != 0, res.stdout
        assert "already locked by another process" in res.stdout, res.stdout
        print("  -> PASS (stray-OK retry, delayed +CPIN: READY recovery, foreign +CLCK tolerance, and flock)")
    finally:
        os.close(lock_fd)
        sim3.close()


def run_serial_ucs2_sms_quirks_test(bin_path: str):
    print("Testing Serial AT UCS2 SMS quirks (AT+CSMP=17,167,0,8/25, ASCII <da> fallback & cache, +CMS ERROR logs)...")

    # Subtest A: Modem requires AT+CSMP with UCS2 DCS (17,167,0,8) before accepting AT+CMGS
    # and terminates the '> ' prompt with \r\n (like SIMCom A7670C)
    sim = AtModemSimulator()
    sim.require_ucs2_csmp = True
    sim.cmgs_prompt = b"\r\n> \r\n"
    phone = MiniSipEndpoint(find_free_udp_port())
    sip_port = find_free_udp_port()
    proc, logs, drain = start_logged_process([
        bin_path, "--modem-backend", "serial", "--serial-port", sim.slave_path,
        "--audio-backend", "alsa", "--audio-in", "null", "--audio-out", "null",
        "--sip-listen", f"127.0.0.1:{sip_port}",
        "--sip-peer", f"sip:phone@127.0.0.1:{phone.port}",
        "--log-level", "debug",
    ])
    try:
        sim.wait_cmd("AT+CSQ", timeout=8.0)
        deadline = time.monotonic() + 5.0
        while not any("bridge running:" in ln for ln in logs):
            if proc.poll() is not None or time.monotonic() >= deadline:
                raise AssertionError(f"Subtest A failed to start:\n{''.join(logs)}")
            time.sleep(0.02)

        assert "AT+CSMP=17,167,0,8" in sim.commands, sim.commands
        resp = phone.send_message(sip_port, "+16505550102", "你好 SMS")
        assert resp["first"].startswith("SIP/2.0 200 "), f"Expected 200 OK with AT+CSMP=17,167,0,8: {resp}"
        cmgs = sim.wait_cmd("CMGS_BODY:", timeout=5.0)
        _, dest, body = cmgs.split(":", 2)
        assert from_ucs2_hex(dest) == "+16505550102", dest
        assert from_ucs2_hex(body) == "你好 SMS", body
        assert not any("unexpected AT response" in ln or "AT timeout" in ln for ln in logs), "".join(logs)

        proc.send_signal(signal.SIGINT)
        assert proc.wait(timeout=5) == 0
        drain.join(timeout=2)
    except Exception:
        print("=== gsm2sip UCS2 CSMP Subtest A output on failure ===")
        print("".join(logs))
        raise
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        drain.join(timeout=2)
        phone.close()
        sim.close()

    # Subtest B: Modem rejects 17,167,0,8 -> falls back to 17,167,0,25, requires ASCII <da>,
    # caches ASCII preference, and surfaces real +CMS ERROR lines
    sim2 = AtModemSimulator()
    sim2.reject_csmp_values = {"17,167,0,8"}
    sim2.require_ucs2_csmp = True
    sim2.cmgs_require_ascii_addr = True
    phone2 = MiniSipEndpoint(find_free_udp_port())
    sip_port2 = find_free_udp_port()
    proc2, logs2, drain2 = start_logged_process([
        bin_path, "--modem-backend", "serial", "--serial-port", sim2.slave_path,
        "--audio-backend", "alsa", "--audio-in", "null", "--audio-out", "null",
        "--sip-listen", f"127.0.0.1:{sip_port2}",
        "--sip-peer", f"sip:phone@127.0.0.1:{phone2.port}",
        "--log-level", "debug",
    ])
    try:
        sim2.wait_cmd("AT+CSQ", timeout=8.0)
        deadline = time.monotonic() + 5.0
        while not any("bridge running:" in ln for ln in logs2):
            if proc2.poll() is not None or time.monotonic() >= deadline:
                raise AssertionError(f"Subtest B failed to start:\n{''.join(logs2)}")
            time.sleep(0.02)

        assert "AT+CSMP=17,167,0,8" in sim2.commands, sim2.commands
        assert "AT+CSMP=17,167,0,25" in sim2.commands, sim2.commands

        # First SMS: tries UCS2-hex addr, gets +CMS ERROR, falls back to ASCII addr & succeeds
        r1 = phone2.send_message(sip_port2, "+16505550102", "Fallback SMS 1 你好")
        assert r1["first"].startswith("SIP/2.0 200 "), r1
        cmgs1 = sim2.wait_cmd(f"CMGS_BODY:+16505550102:", timeout=5.0)
        _, _, b1 = cmgs1.split(":", 2)
        assert from_ucs2_hex(b1) == "Fallback SMS 1 你好", b1
        assert f'AT+CMGS="{to_ucs2_hex("+16505550102")}"' in sim2.commands
        assert 'AT+CMGS="+16505550102"' in sim2.commands

        # Second SMS: uses cached ASCII addr directly (no UCS2-hex retry)
        cmd_mark = len(sim2.commands)
        r2 = phone2.send_message(sip_port2, "+16505550103", "Cached ASCII addr")
        assert r2["first"].startswith("SIP/2.0 200 "), r2
        sim2.wait_cmd("CMGS_BODY:+16505550103:", timeout=5.0)
        recent_cmgs = [c for c in sim2.commands[cmd_mark:] if c.startswith("AT+CMGS=")]
        assert recent_cmgs == ['AT+CMGS="+16505550103"'], recent_cmgs

        # Third SMS: modem returns genuine +CMS ERROR -> 503 + exact error logged
        sim2.cmgs_force_error = "+CMS ERROR: SMSC address unknown"
        log_mark = len(logs2)
        r3 = phone2.send_message(sip_port2, "+16505550104", "Expect error log")
        assert r3["first"].startswith("SIP/2.0 503 "), r3
        deadline = time.monotonic() + 3.0
        while not any("+CMS ERROR: SMSC address unknown" in ln and "SMS send" in ln for ln in logs2[log_mark:]):
            assert time.monotonic() < deadline, "".join(logs2[log_mark:])
            time.sleep(0.02)

        proc2.send_signal(signal.SIGINT)
        assert proc2.wait(timeout=5) == 0
        drain2.join(timeout=2)
        print("  -> PASS (AT+CSMP=17,167,0,8/25, ASCII <da> fallback & cache, and +CMS ERROR logging)")
    except Exception:
        print("=== gsm2sip UCS2 CSMP Subtest B output on failure ===")
        print("".join(logs2))
        raise
    finally:
        if proc2.poll() is None:
            proc2.kill()
            proc2.wait()
        drain2.join(timeout=2)
        phone2.close()
        sim2.close()


def run_serial_sms_during_call_test(bin_path):
    print("Testing multipart SMS during a delayed call status poll...")
    sim = AtModemSimulator(supports_pdu=True)
    phone = MiniSipEndpoint(0)
    sip_port = find_free_udp_port()
    poll_started = threading.Event()
    release_poll = threading.Event()
    number = "+16505550102"
    late_status = f'+CLCC: 1,0,0,0,0,"{number}",145,""'

    def delayed_clcc():
        poll_started.set()
        release_poll.wait(timeout=4)
        return [late_status]

    proc, logs, drain = start_logged_process([
        bin_path, "--modem-backend", "serial", "--serial-port", sim.slave_path,
        "--audio-backend", "alsa", "--audio-in", "null", "--audio-out", "null",
        "--sip-listen", f"127.0.0.1:{sip_port}",
        "--sip-peer", f"sip:phone@127.0.0.1:{phone.port}", "--log-level", "debug",
    ])
    try:
        deadline = time.monotonic() + 5
        while not any("bridge running:" in line for line in logs):
            assert proc.poll() is None and time.monotonic() < deadline, "".join(logs)
            time.sleep(0.02)

        call_id = phone.send_invite(sip_port, number)
        sim.wait_cmd(f"ATD{number};")
        sim.call_state = 0
        answer = phone.wait_for(lambda p: p["headers"].get("call-id") == call_id
                                and p["first"].startswith("SIP/2.0 200 "))
        phone.send_ack(sip_port, answer, number)
        sim.clcc_override = delayed_clcc
        assert poll_started.wait(timeout=3), "".join(logs)

        first_part = sms_deliver_pdu("+15551234567", "Hello ", concat=(42, 2, 1, False))
        sim.write_sms_pdu(first_part)
        # The modem delivers the remaining part after the old 800 ms deadline.
        time.sleep(1.2)
        sim.write_sms_pdu(sms_deliver_pdu("+15551234567", "during the call",
                                         concat=(42, 2, 2, False)))
        message = phone.wait_for(lambda p: p["first"].startswith("MESSAGE "), timeout=2)
        assert message["body"] == "[+15551234567] Hello during the call", message

        bye = phone.send_bye(sip_port, answer, number)
        assert bye["first"].startswith("SIP/2.0 200 "), bye
        release_poll.set()
        sim.wait_cmd("AT+CHUP")
        proc.send_signal(signal.SIGINT)
        assert proc.wait(timeout=5) == 0
        drain.join(timeout=2)

        trace = "".join(logs)
        assert "AT timeout on 'AT+CLCC'" not in trace, trace
        assert "unexpected AT response" not in trace, trace
        reply = trace.index(f"<< {late_status}")
        while_poll_pending = trace[trace.index(first_part.hex().upper()):reply]
        assert ">> AT+CLCC" not in while_poll_pending, trace
        assert reply < trace.index(">> AT+CHUP"), trace
        print("  -> PASS (multipart SMS forwarded and delayed CLCC completed before hangup)")
    finally:
        release_poll.set()
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        drain.join(timeout=2)
        phone.close()
        sim.close()


def run_serial_multipart_sms_test(bin_path):
    print("Testing multipart SMS reassembly from direct and stored PDUs...")
    sim = AtModemSimulator(supports_pdu=True)
    phone = MiniSipEndpoint(0)
    phone.auto_reply_sms = False
    port = find_free_udp_port()
    proc, logs, drain = start_logged_process([
        bin_path, "--modem-backend", "serial", "--serial-port", sim.slave_path,
        "--audio-backend", "alsa", "--audio-in", "null", "--audio-out", "null",
        "--sip-listen", f"127.0.0.1:{port}", "--sip-peer", f"sip:phone@127.0.0.1:{phone.port}",
        "--delete-sms", "--log-level", "debug",
    ])
    sender = "+18005550111"

    def expect_message(text):
        body = f"[{sender}] {text}"
        message = phone.wait_for(lambda p: p["first"].startswith("MESSAGE ") and p["body"] == body)
        assert message["headers"].get("x-gsm-sender") == sender, message
        assert int(message["headers"]["content-length"]) == len(body.encode("utf-8")), message
        return message

    def stored_part(index, text, concat, ucs2=True):
        sim.stored_sms[index] = sms_deliver_pdu(sender, text, concat, ucs2)
        sim.write_urc(f'+CMTI: "SM",{index}')
        sim.wait_cmd(f"AT+CMGR={index}")

    try:
        sim.wait_cmd("AT+CSQ")
        # Text-mode CMGS still works, then the modem returns to PDU mode.
        reply = phone.send_message(port, sender, "Outgoing SMS 你好")
        assert reply["first"].startswith("SIP/2.0 200 "), reply
        assert sim.sms_mode == 0, sim.commands

        last = sms_deliver_pdu(sender, "world ^€@", (0x2A, 2, 2, False))
        sim.write_sms_pdu(last)
        sim.write_sms_pdu(last)
        sim.write_sms_pdu(sms_deliver_pdu(sender, "invalid", (0x2A, 2, 0, False)))
        # A 16-bit reference with the same numeric value is a separate message.
        stored_part(7, "世界🙂", (0x2A, 2, 2, True))
        time.sleep(0.2)
        assert not phone.received_sip_messages
        assert "AT+CMGD=7" not in sim.commands

        sim.write_sms_pdu(sms_deliver_pdu(sender, "Hello ", (0x2A, 2, 1, False)))
        direct = expect_message("Hello world ^€@")
        phone._send_reply(direct, 200, "OK")

        stored_part(8, "你好", (0x2A, 2, 1, True))
        stored = expect_message("你好世界🙂")
        assert all(f"AT+CMGD={i}" not in sim.commands for i in (7, 8))
        phone._send_reply(stored, 200, "OK")
        for index in (7, 8):
            sim.wait_cmd(f"AT+CMGD={index}")

        stored_part(9, " via storage", (0x1234, 2, 2, True))
        sim.write_sms_pdu(sms_deliver_pdu(sender, "Mixed delivery", (0x1234, 2, 1, True), ucs2=True))
        phone._send_reply(expect_message("Mixed delivery via storage"), 404, "Not Found")

        # Exercise full-size GSM-7 parts and a complete body beyond 2048 bytes.
        texts = [f"{part:02d}" + "x" * 151 for part in range(1, 16)]
        for part in reversed(range(1, 16)):
            sim.write_sms_pdu(sms_deliver_pdu(sender, texts[part - 1], (3, 15, part, False)))
        phone._send_reply(expect_message("".join(texts)), 200, "OK")
        sim.write_sms_pdu(sms_deliver_pdu(sender, "Standalone UCS2", ucs2=True))
        phone._send_reply(expect_message("Standalone UCS2"), 200, "OK")
        assert len({packet["headers"]["call-id"] for packet in phone.received_sip_messages}) == 5
        assert "AT+CMGD=9" not in sim.commands

        proc.send_signal(signal.SIGINT)
        assert proc.wait(timeout=5) == 0
        print("  -> PASS (GSM-7, UCS2, both reference widths, duplicate and out-of-order parts, stored deletion)")
    except Exception:
        print("".join(logs))
        raise
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        drain.join(timeout=2)
        phone.close()
        sim.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", nargs="?", type=Path,
                        default=Path(__file__).resolve().parents[1] / "build/gsm2sip")
    parser.add_argument("--simulator-only", action="store_true",
                        help="skip the live modem check and use ALSA null audio")
    parser.add_argument("--serial-voice-only", action="store_true",
                        help="test an SMS-disabled serial build with diagnostics enabled")
    args = parser.parse_args()
    bin_path = str(args.binary.resolve())
    if args.serial_voice_only:
        run_serial_notification_framing_test(bin_path)
        return
    if not args.simulator_only:
        run_mm_no_sim_test(bin_path)
    run_pty_e2e_tests(bin_path, use_null_audio=args.simulator_only)
    run_registration_test(bin_path)
    run_local_registration_test(bin_path)
    run_stale_registration_test(bin_path)
    run_passwordless_registration_test(bin_path)
    with tempfile.TemporaryDirectory(prefix="gsm2sip-voice-") as voice_fixture_dir:
        write_dummy_voice_fixture(voice_fixture_dir)
        run_dummy_test(bin_path, voice_fixture_dir)
        run_sip_connection_loss_test(bin_path)
        run_dummy_early_media_test(bin_path, voice_fixture_dir)
    run_mm_mock_dbus_test(bin_path)
    run_caller_id_wait_test(bin_path)
    run_serial_volte_quirks_test(bin_path)
    run_serial_sim_recovery_and_contention_test(bin_path)
    run_serial_ucs2_sms_quirks_test(bin_path)
    run_serial_sms_during_call_test(bin_path)
    run_serial_multipart_sms_test(bin_path)
    try:
        find_free_udp_port("::1")
    except OSError as exc:
        if exc.errno not in (errno.EAFNOSUPPORT, errno.EPROTONOSUPPORT, errno.EADDRNOTAVAIL):
            raise
        print(f"Skipping IPv6 integration tests because IPv6 loopback is unavailable ({exc})")
    else:
        run_dual_stack_test(bin_path)
        run_pty_e2e_tests(bin_path, use_null_audio=True, ip="::1")
        run_registration_test(bin_path, ip="::1")
        run_local_registration_test(bin_path, ip="::1")
        run_stale_registration_test(bin_path, ip="::1")
    print("All integration tests PASSED!")


if __name__ == "__main__":
    main()
