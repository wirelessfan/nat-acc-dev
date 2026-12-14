"""V0.9.5.1 USB RNDIS Aggregate Framing, Independent Reference Decoder & Golden Vector Suite.

Strictly implements docs/06_RNDIS_SDIO_FORMATS.md §1 & §4 and docs/07_UNI_NETBUF_AND_REPLAY.md:
  - 44 B RNDIS_PACKET_MSG header (11 x LE32, matching rndis_pkt_hdr_t)
  - RX aggregate: 4 B step = align4(MessageLength), pad outside MessageLength (or inside)
  - TX SG aggregate: 8 B alignment for next message, pad = align8(44+L)-(44+L) added into
    previous MessageLength while DataLength stays L; last message has no inter-frame pad;
    exact 512 B total transfer appends 1 termination byte (0x00) counted separately
  - Independent Python reference decoder with strict boundary checks, error-offset tracking,
    partial commit preservation, PPI/OOB/VcHandle/Reserved slow-path routing, and USB 1 B
    termination recognition.
"""
from __future__ import annotations

import hashlib
import struct
from dataclasses import dataclass, field
from typing import Sequence

from bidi_replay import eth_frame, tcp_packet

RNDIS_PACKET_MSG = 0x00000001
RNDIS_HDR_BYTES = 44
RNDIS_DEFAULT_DATA_OFFSET = 36
ETH_HDR_BYTES = 14
USB_HS_MAX_PKT = 512

GOLDEN_RNDIS_RX_478_SHA256 = "11addd4680c236a2d6e38db8ee99c34fddf5d50969d1e53bdf3b4811605d64e3"
GOLDEN_RNDIS_TX_482_SHA256 = "d84665f9df78e70d5fd3682132866ead0d336ea76d26e4f6005fe319c5e88839"


def align_up(x: int, n: int) -> int:
    return (x + (n - 1)) & ~(n - 1)


@dataclass
class RndisDecodedFrame:
    frame_index: int
    block_off: int
    msg_len: int
    step: int
    data_offset: int
    l2_off: int
    l2_len: int
    l3_off: int
    l3_len: int
    eth_bytes: bytes
    l3_bytes: bytes
    slow_path: bool = False
    slow_reason: str = ""
    eth_pad_bytes: int = 0
    rndis_pad_bytes: int = 0


@dataclass
class RndisDecodeResult:
    valid_bytes: int
    frames: list[RndisDecodedFrame] = field(default_factory=list)
    usb_term_bytes: int = 0
    total_rndis_pad_bytes: int = 0
    total_eth_pad_bytes: int = 0
    error_offset: int | None = None
    error_reason: str = ""

    @property
    def ok(self) -> bool:
        return self.error_offset is None


@dataclass
class RndisPackResult:
    wire_bytes: bytes
    frame_offsets: list[int]
    msg_lengths: list[int]
    rndis_pad_bytes: int
    usb_term_bytes: int
    sg_segments: int


def pack_rndis_header(
    msg_len: int,
    data_len: int,
    *,
    msg_type: int = RNDIS_PACKET_MSG,
    data_offset: int = RNDIS_DEFAULT_DATA_OFFSET,
    oob_offset: int = 0,
    oob_len: int = 0,
    num_oob: int = 0,
    ppi_offset: int = 0,
    ppi_len: int = 0,
    vc_handle: int = 0,
    reserved: int = 0,
) -> bytes:
    return struct.pack(
        "<11I",
        msg_type,
        msg_len,
        data_offset,
        data_len,
        oob_offset,
        oob_len,
        num_oob,
        ppi_offset,
        ppi_len,
        vc_handle,
        reserved,
    )


def pack_rndis_rx_aggregate(
    eth_frames: Sequence[bytes],
    *,
    data_offset: int = RNDIS_DEFAULT_DATA_OFFSET,
    pad_in_msg_len: bool = False,
    align: int = 4,
    trailing_pad: int = 0,
    usb_zlp_term: bool = False,
    per_frame_overrides: dict[int, dict[str, int]] | None = None,
) -> RndisPackResult:
    """Pack Ethernet frames into an RNDIS RX (4 B step) or TX SG (8 B aligned) byte stream."""
    out = bytearray()
    frame_offsets: list[int] = []
    msg_lengths: list[int] = []
    total_pad = 0
    sg_segs = 0
    overrides = per_frame_overrides or {}

    for idx, eth in enumerate(eth_frames):
        is_last = idx == len(eth_frames) - 1
        ov = overrides.get(idx, {})
        d_off = ov.get("data_offset", data_offset)
        d_total = 8 + d_off
        if d_total < RNDIS_HDR_BYTES:
            raise ValueError(f"data_offset={d_off} gives D={d_total} < 44")
        hdr_gap = d_total - RNDIS_HDR_BYTES
        l_len = len(eth)
        base_m = d_total + l_len

        if not is_last:
            aligned_m = align_up(base_m, align)
            pad_len = aligned_m - base_m
        else:
            pad_len = trailing_pad

        msg_len = (base_m + pad_len) if pad_in_msg_len else base_m
        hdr = pack_rndis_header(
            msg_len=ov.get("msg_len", msg_len),
            data_len=ov.get("data_len", l_len),
            msg_type=ov.get("msg_type", RNDIS_PACKET_MSG),
            data_offset=d_off,
            oob_offset=ov.get("oob_offset", 0),
            oob_len=ov.get("oob_len", 0),
            num_oob=ov.get("num_oob", 0),
            ppi_offset=ov.get("ppi_offset", 0),
            ppi_len=ov.get("ppi_len", 0),
            vc_handle=ov.get("vc_handle", 0),
            reserved=ov.get("reserved", 0),
        )

        frame_offsets.append(len(out))
        msg_lengths.append(ov.get("msg_len", msg_len))
        out.extend(hdr)
        if hdr_gap:
            out.extend(b"\x00" * hdr_gap)
        out.extend(eth)
        if pad_len:
            out.extend(b"\x00" * pad_len)
            total_pad += pad_len
        # TX SG models separate header (+gap) segment, payload segment, and optional pad segment
        sg_segs += 2 + (1 if pad_len else 0)

    usb_term = 0
    if usb_zlp_term and len(out) > 0 and (len(out) % USB_HS_MAX_PKT) == 0:
        out.append(0x00)
        usb_term = 1
        sg_segs += 1

    return RndisPackResult(
        wire_bytes=bytes(out),
        frame_offsets=frame_offsets,
        msg_lengths=msg_lengths,
        rndis_pad_bytes=total_pad,
        usb_term_bytes=usb_term,
        sg_segments=sg_segs,
    )


def pack_rndis_tx_sg_aggregate(
    eth_frames: Sequence[bytes],
    *,
    data_offset: int = RNDIS_DEFAULT_DATA_OFFSET,
    usb_zlp_term: bool = True,
) -> RndisPackResult:
    """Pack Ethernet frames using the TX SG 8 B alignment rule (pad added into previous M)."""
    return pack_rndis_rx_aggregate(
        eth_frames,
        data_offset=data_offset,
        pad_in_msg_len=True,
        align=8,
        trailing_pad=0,
        usb_zlp_term=usb_zlp_term,
    )


def decode_rndis_rx_aggregate(
    blob: bytes,
    *,
    usb_term_policy: bool = True,
) -> RndisDecodeResult:
    """Independent reference RNDIS RX decoder strictly matching docs/06_RNDIS_SDIO_FORMATS.md §1.2."""
    total_len = len(blob)
    res = RndisDecodeResult(valid_bytes=total_len)
    cursor = 0
    idx = 0

    while cursor < total_len:
        rem = total_len - cursor
        # Recognize exact 512 B + 1 B USB termination byte only under explicit USB policy
        if (
            usb_term_policy
            and rem == 1
            and cursor > 0
            and (cursor % USB_HS_MAX_PKT) == 0
        ):
            res.usb_term_bytes = 1
            break

        if rem < RNDIS_HDR_BYTES:
            res.error_offset = cursor
            res.error_reason = f"truncated_hdr(rem={rem})"
            break

        (
            msg_type,
            msg_len,
            data_offset,
            data_len,
            oob_off,
            oob_len,
            num_oob,
            ppi_off,
            ppi_len,
            vc_handle,
            reserved,
        ) = struct.unpack_from("<11I", blob, cursor)

        if msg_type != RNDIS_PACKET_MSG or msg_len < RNDIS_HDR_BYTES or msg_len > rem:
            res.error_offset = cursor
            res.error_reason = f"bad_type_or_len(type={msg_type},M={msg_len},rem={rem})"
            break

        if data_offset > msg_len - 8:
            res.error_offset = cursor
            res.error_reason = f"bad_data_offset(off={data_offset},M={msg_len})"
            break

        d_off = 8 + data_offset
        if d_off < RNDIS_HDR_BYTES or data_len > msg_len - d_off:
            res.error_offset = cursor
            res.error_reason = f"bad_data_range(D={d_off},L={data_len},M={msg_len})"
            break

        step = align_up(msg_len, 4)
        if msg_len == rem:
            next_cursor = cursor + msg_len
            inter_pad = 0
        elif usb_term_policy and (cursor + msg_len) % USB_HS_MAX_PKT == 0 and rem == msg_len + 1:
            next_cursor = cursor + msg_len
            inter_pad = 0
        else:
            if step > rem:
                res.error_offset = cursor
                res.error_reason = f"bad_step(step={step},rem={rem})"
                break
            next_cursor = cursor + step
            inter_pad = step - msg_len

        in_msg_pad = msg_len - (d_off + data_len)
        rndis_pad = in_msg_pad + inter_pad
        res.total_rndis_pad_bytes += rndis_pad

        l2_off = cursor + d_off
        eth_bytes = blob[l2_off : l2_off + data_len]

        slow_path = False
        slow_reason = ""
        l3_off = l2_off
        l3_len = 0
        l3_bytes = b""
        eth_pad = 0

        if oob_off or oob_len or num_oob or ppi_off or ppi_len or vc_handle or reserved:
            slow_path = True
            slow_reason = "rndis_ext_oob_ppi_vc"
        elif data_len < ETH_HDR_BYTES:
            slow_path = True
            slow_reason = "short_eth"
        else:
            ethertype = struct.unpack_from("!H", eth_bytes, 12)[0]
            if ethertype != 0x0800:
                slow_path = True
                slow_reason = f"non_ipv4_0x{ethertype:04x}"
            elif data_len - ETH_HDR_BYTES < 20:
                slow_path = True
                slow_reason = "short_ipv4"
            else:
                ip_tot_len = struct.unpack_from("!H", eth_bytes, ETH_HDR_BYTES + 2)[0]
                if ip_tot_len < 20 or ip_tot_len > data_len - ETH_HDR_BYTES:
                    slow_path = True
                    slow_reason = "bad_ip_tot_len"
                else:
                    l3_off = l2_off + ETH_HDR_BYTES
                    l3_len = ip_tot_len
                    l3_bytes = eth_bytes[ETH_HDR_BYTES : ETH_HDR_BYTES + ip_tot_len]
                    eth_pad = (data_len - ETH_HDR_BYTES) - ip_tot_len
                    res.total_eth_pad_bytes += eth_pad

        res.frames.append(
            RndisDecodedFrame(
                frame_index=idx,
                block_off=cursor,
                msg_len=msg_len,
                step=next_cursor - cursor,
                data_offset=data_offset,
                l2_off=l2_off,
                l2_len=data_len,
                l3_off=l3_off,
                l3_len=l3_len,
                eth_bytes=eth_bytes,
                l3_bytes=l3_bytes,
                slow_path=slow_path,
                slow_reason=slow_reason,
                eth_pad_bytes=eth_pad,
                rndis_pad_bytes=rndis_pad,
            )
        )
        idx += 1
        cursor = next_cursor

    return res


def build_golden_297_64_frames() -> tuple[list[bytes], list[bytes]]:
    """Build the exact 297 B + 64 B golden L3 and Ethernet frames from docs/06 §4."""
    ip0 = tcp_packet("192.168.1.10", 50000, "198.51.100.10", 443, b"\x00" * 257)
    ip1 = tcp_packet("192.168.1.10", 50000, "198.51.100.10", 443, b"\x00" * 24)
    assert len(ip0) == 297 and len(ip1) == 64
    da = bytes.fromhex("020000000001")
    sa = bytes.fromhex("020000000010")
    eth0 = eth_frame(ip0)
    eth1 = eth_frame(ip1)
    assert len(eth0) == 311 and len(eth1) == 78
    return [ip0, ip1], [eth0, eth1]


def verify_rndis_golden_vectors() -> dict[str, object]:
    """Verify docs/06 §1.3 & §4 golden SHA-256 vectors plus all boundary/error edge cases."""
    ips, eths = build_golden_297_64_frames()

    # 1. RX 478 B golden vector (pad outside M0, 4 B step)
    rx_pack = pack_rndis_rx_aggregate(eths, pad_in_msg_len=False, align=4)
    assert len(rx_pack.wire_bytes) == 478, f"Expected 478 B, got {len(rx_pack.wire_bytes)}"
    rx_sha = hashlib.sha256(rx_pack.wire_bytes).hexdigest()
    assert rx_sha == GOLDEN_RNDIS_RX_478_SHA256, f"RX 478 SHA mismatch: {rx_sha}"
    rx_dec = decode_rndis_rx_aggregate(rx_pack.wire_bytes)
    assert rx_dec.ok and len(rx_dec.frames) == 2
    assert [f.l3_bytes for f in rx_dec.frames] == ips
    assert [f.l2_off for f in rx_dec.frames] == [44, 400]
    assert [f.l3_off for f in rx_dec.frames] == [58, 414]

    # 2. TX SG 482 B golden vector (pad inside M0, 8 B alignment)
    tx_pack = pack_rndis_tx_sg_aggregate(eths, usb_zlp_term=True)
    assert len(tx_pack.wire_bytes) == 482, f"Expected 482 B, got {len(tx_pack.wire_bytes)}"
    tx_sha = hashlib.sha256(tx_pack.wire_bytes).hexdigest()
    assert tx_sha == GOLDEN_RNDIS_TX_482_SHA256, f"TX 482 SHA mismatch: {tx_sha}"
    tx_dec = decode_rndis_rx_aggregate(tx_pack.wire_bytes)
    assert tx_dec.ok and len(tx_dec.frames) == 2
    assert [f.l3_bytes for f in tx_dec.frames] == ips
    assert [f.l2_off for f in tx_dec.frames] == [44, 404]
    assert [f.l3_off for f in tx_dec.frames] == [58, 418]

    # 3. Edge case: DataOffset=40 (legal 4 B header gap)
    gap_pack = pack_rndis_rx_aggregate(eths, data_offset=40, pad_in_msg_len=False, align=4)
    gap_dec = decode_rndis_rx_aggregate(gap_pack.wire_bytes)
    assert gap_dec.ok and len(gap_dec.frames) == 2
    assert [f.l3_bytes for f in gap_dec.frames] == ips
    assert gap_dec.frames[0].l2_off == 48

    # 4. Edge case: DataOffset=0 (illegal lower bound D=8 < 44) -> reject cleanly
    bad_off = bytearray(rx_pack.wire_bytes)
    struct.pack_into("<I", bad_off, 8, 0)
    bad_dec = decode_rndis_rx_aggregate(bytes(bad_off))
    assert not bad_dec.ok and bad_dec.error_offset == 0 and len(bad_dec.frames) == 0

    # 5. Edge case: last message truncated short pad -> frame 0 preserved, error at frame 1
    trunc_dec = decode_rndis_rx_aggregate(rx_pack.wire_bytes[:-5])
    assert not trunc_dec.ok and len(trunc_dec.frames) == 1 and trunc_dec.frames[0].l3_bytes == ips[0]
    assert trunc_dec.error_offset == 356

    # 6. Edge case: non-zero PPI -> routed to slow path, raw frame preserved
    ppi_pack = pack_rndis_rx_aggregate(
        eths,
        per_frame_overrides={1: {"ppi_offset": 36, "ppi_len": 4}},
    )
    ppi_dec = decode_rndis_rx_aggregate(ppi_pack.wire_bytes)
    assert ppi_dec.ok and len(ppi_dec.frames) == 2
    assert not ppi_dec.frames[0].slow_path
    assert ppi_dec.frames[1].slow_path and ppi_dec.frames[1].eth_bytes == eths[1]

    # 7. Edge case: exact 512 B TX transfer + 1-byte USB termination (513 B)
    # 44 + 468 = 512 B (468 B ETH = 14 B ETH + 454 B IPv4 = 20+20+414 B payload)
    ip_512 = tcp_packet("192.168.1.10", 50000, "198.51.100.10", 443, b"\x00" * 414)
    eth_512 = eth_frame(ip_512)
    assert 44 + len(eth_512) == 512
    term_pack = pack_rndis_tx_sg_aggregate([eth_512], usb_zlp_term=True)
    assert len(term_pack.wire_bytes) == 513 and term_pack.usb_term_bytes == 1
    term_dec = decode_rndis_rx_aggregate(term_pack.wire_bytes, usb_term_policy=True)
    assert term_dec.ok and term_dec.usb_term_bytes == 1 and len(term_dec.frames) == 1
    assert term_dec.frames[0].l3_bytes == ip_512
    # Without USB termination policy, the 1-byte tail must NOT be silently swallowed
    term_dec_strict = decode_rndis_rx_aggregate(term_pack.wire_bytes, usb_term_policy=False)
    assert not term_dec_strict.ok and term_dec_strict.error_offset == 512

    return {
        "rx_478_sha256": rx_sha,
        "tx_482_sha256": tx_sha,
        "rx_478_l3_total": sum(len(x) for x in ips),
        "data_offset_40_ok": True,
        "data_offset_0_rejected": True,
        "short_tail_partial_commit": True,
        "ppi_slow_path_ok": True,
        "tx_512_usb_term_ok": True,
    }


if __name__ == "__main__":
    import json
    import sys
    from pathlib import Path
    root = Path(__file__).resolve().parent.parent
    for sub in ("tools", "scripts"):
        if str(root / sub) not in sys.path:
            sys.path.insert(0, str(root / sub))
    res = verify_rndis_golden_vectors()
    print("PASS [RNDIS Golden Vectors & Edge Cases]")
    print(json.dumps(res, indent=2))
