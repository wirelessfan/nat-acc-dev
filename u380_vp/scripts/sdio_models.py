"""V0.9.5.2 Independent Python Reference Models for AIC Wi-Fi SDIO RX & ADMA TX Aggregation.

Supports two distinct chip profiles confirmed against SDK v1.2.0 & platform ADMA SG driver:
  - aic_dw_adma   (8800DW / 8800DC): 50 MHz 4-bit (25 MB/s raw), SDIO TX byte3 = 0x00
  - aic_d40l_adma (8800D40L / 8800D80): 100 MHz 4-bit (50 MB/s raw), SDIO TX byte3 = CRC-8 (poly 0x07)

TX ADMA per-frame layout:
  [0..3]   SDIO 4 B envelope: LE16(member_len - 4) | 0x01 | byte3 (0x00 or CRC-8)
  [4..7]   Zero 4 B (ADMA alignment word)
  [8..35]  HostDesc 28 B (serialized prefix of 52 B hostdesc)
  [36..]   L3 Data + pad4 -> member_len = align4(36 + len(l3))
  Bus CMD53 transfer padded to 512 B block granularity (bus_bytes = align512(valid_bytes)).
"""
from __future__ import annotations

import hashlib
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Iterable, Sequence

_U380_ROOT = Path(__file__).resolve().parent.parent
for _sub in ("tools", "scripts"):
    if str(_U380_ROOT / _sub) not in sys.path:
        sys.path.insert(0, str(_U380_ROOT / _sub))

from bidi_replay import tcp_packet  # noqa: E402

SDIO_BLOCK_SIZE = 512
SDIO_ADMA_MAX_DESCS = 136
SDIO_RESERVED_CREDITS = 2
SDIO_RX_DATA_HDR_LEN = 60
SDIO_RX_MSG_HDR_LEN = 4
SDIO_TX_ENV_LEN = 4
SDIO_TX_ZERO_LEN = 4
SDIO_TX_HOSTDESC_LEN = 28
SDIO_TX_PREFIX_LEN = SDIO_TX_ENV_LEN + SDIO_TX_ZERO_LEN + SDIO_TX_HOSTDESC_LEN  # 36 B

SDIO_TYPE_DATA = 0x00
SDIO_TYPE_CTRL_RESP = 0x11
SDIO_TYPE_TX_CFM = 0x12
SDIO_TYPE_LOG = 0x13

SNAP_IPV4 = bytes.fromhex("aaaa030000000800")

GOLDEN_SDIO_RX_576_SHA256 = "24e49778e2288308e58574812b196c910816452f5f5942f0bf4ec964479c2b50"


@dataclass(frozen=True)
class SdioChipProfile:
    name: str
    family: str
    clock_mhz: int
    bus_width_bits: int
    raw_mb_s: float
    use_crc8: bool
    max_adma_descs: int = SDIO_ADMA_MAX_DESCS
    reserved_credits: int = SDIO_RESERVED_CREDITS
    block_size: int = SDIO_BLOCK_SIZE


CHIP_PROFILES: dict[str, SdioChipProfile] = {
    "aic_dw_adma": SdioChipProfile(
        name="aic_dw_adma",
        family="8800DW/8800DC",
        clock_mhz=50,
        bus_width_bits=4,
        raw_mb_s=25.0,
        use_crc8=False,
    ),
    "aic_d40l_adma": SdioChipProfile(
        name="aic_d40l_adma",
        family="8800D40L/8800D80",
        clock_mhz=100,
        bus_width_bits=4,
        raw_mb_s=50.0,
        use_crc8=True,
    ),
}


def align4(x: int) -> int:
    return (x + 3) & ~3


def align512(x: int) -> int:
    return (x + 511) & ~511


def crc8_poly07(data: bytes) -> int:
    """CRC-8 with polynomial 0x07, init 0x00, no reflect/xorout (AIC 8800D80/D40L SDIO header)."""
    crc = 0
    for b in data:
        crc ^= b
        for _ in range(8):
            if crc & 0x80:
                crc = ((crc << 1) ^ 0x07) & 0xFF
            else:
                crc = (crc << 1) & 0xFF
    return crc


def build_80211_data_frame(
    l3: bytes,
    *,
    da: bytes,
    sa: bytes,
    bssid: bytes = b"\x00" * 6,
    qos: bool = True,
    protected: bool = True,
    sec_hdr_len: int = 8,
    ethertype: int = 0x0800,
    to_ds: bool = True,
    from_ds: bool = False,
    qos_ctrl: int = 0,
    seq_ctrl: int = 0,
) -> bytes:
    """Build an 802.11 3-address Data / QoS Data frame with RFC1042 SNAP + L3."""
    fc0 = 0x88 if qos else 0x08
    fc1 = (0x01 if to_ds else 0x00) | (0x02 if from_ds else 0x00) | (0x40 if protected else 0x00)
    if to_ds and not from_ds:
        a1, a2, a3 = bssid, sa, da
    elif not to_ds and from_ds:
        a1, a2, a3 = da, bssid, sa
    else:
        a1, a2, a3 = da, sa, bssid
    hdr = bytearray()
    hdr += bytes([fc0, fc1, 0x00, 0x00])
    hdr += a1 + a2 + a3
    hdr += struct.pack("<H", seq_ctrl & 0xFFFF)
    if qos:
        hdr += struct.pack("<H", qos_ctrl & 0xFFFF)
    if protected and sec_hdr_len > 0:
        hdr += b"\x00" * sec_hdr_len
    snap = bytes.fromhex("aaaa03000000") + struct.pack("!H", ethertype & 0xFFFF)
    return bytes(hdr) + snap + l3


@dataclass
class SdioRxBlockSpec:
    block_type: int  # 0x00 data, 0x11/0x12/0x13 msg
    payload: bytes   # 802.11 frame for data, raw body for msg
    status: int = 0
    rx_flags: int = 0x40
    mpdu_cnt: int = 0


@dataclass
class SdioRxPackResult:
    valid_bytes: bytes
    bus_bytes: bytes
    pad4_bytes: int
    bus_pad_bytes: int
    data_count: int
    msg_count: int


def pack_sdio_tx_cfm_payload(hostids: Sequence[int]) -> bytes:
    """Pack little-endian uint32 hostid list for SDIO RX 0x12 TX confirm message body."""
    return b"".join(struct.pack("<I", int(h) & 0xFFFFFFFF) for h in hostids)


def pack_sdio_rx_aggregate(
    blocks: Sequence[SdioRxBlockSpec],
    *,
    append_terminator: bool = True,
    pad_to_512: bool = True,
) -> SdioRxPackResult:
    out = bytearray()
    pad4_total = 0
    data_cnt = 0
    msg_cnt = 0
    for blk in blocks:
        n = len(blk.payload)
        btype_masked = blk.block_type & 0x7F
        if btype_masked == SDIO_TYPE_DATA:
            hdr = bytearray(SDIO_RX_DATA_HDR_LEN)
            struct.pack_into("<HBB", hdr, 0, n, blk.block_type & 0xFF, blk.mpdu_cnt & 0xFF)
            struct.pack_into("<I", hdr, 0x24, blk.status & 0xFFFFFFFF)
            struct.pack_into("<I", hdr, 0x30, blk.rx_flags & 0xFFFFFFFF)
            raw_len = SDIO_RX_DATA_HDR_LEN + n
            p4 = align4(raw_len) - raw_len
            out += hdr + blk.payload + (b"\x00" * p4)
            pad4_total += p4
            data_cnt += 1
        elif btype_masked in (SDIO_TYPE_CTRL_RESP, SDIO_TYPE_TX_CFM, SDIO_TYPE_LOG):
            hdr = struct.pack("<HBB", n, blk.block_type & 0xFF, blk.mpdu_cnt & 0xFF)
            raw_len = SDIO_RX_MSG_HDR_LEN + n
            p4 = align4(raw_len) - raw_len
            out += hdr + blk.payload + (b"\x00" * p4)
            pad4_total += p4
            msg_cnt += 1
        else:
            raise ValueError(f"Unsupported SDIO RX block type: 0x{blk.block_type:02X}")

    if append_terminator:
        out += b"\x00\x00\x00\x00"
    valid_b = bytes(out)
    if pad_to_512:
        bus_len = align512(len(valid_b))
        bus_pad = bus_len - len(valid_b)
        bus_b = valid_b + (b"\x00" * bus_pad)
    else:
        bus_pad = 0
        bus_b = valid_b
    return SdioRxPackResult(
        valid_bytes=valid_b,
        bus_bytes=bus_b,
        pad4_bytes=pad4_total,
        bus_pad_bytes=bus_pad,
        data_count=data_cnt,
        msg_count=msg_cnt,
    )


@dataclass
class SdioDecodedFrame:
    block_offset: int
    eth_bytes: bytes
    l3_bytes: bytes
    da: bytes
    sa: bytes
    ethertype: int
    vif: int
    sta: int
    punt_reason: str | None = None


@dataclass
class SdioDecodedMsg:
    block_offset: int
    msg_type: int
    body: bytes


@dataclass
class SdioRxDecodeResult:
    frames: list[SdioDecodedFrame] = field(default_factory=list)
    messages: list[SdioDecodedMsg] = field(default_factory=list)
    error_offset: int | None = None
    error_reason: str | None = None


def decode_sdio_rx_aggregate(wire: bytes) -> SdioRxDecodeResult:
    res = SdioRxDecodeResult()
    total = len(wire)
    cur = 0
    while cur < total:
        rem = total - cur
        if rem < 4:
            res.error_offset = cur
            res.error_reason = "short_header"
            break
        n, raw_btype, _mcnt = struct.unpack_from("<HBB", wire, cur)
        if n == 0:
            break
        btype = raw_btype & 0x7F
        if btype == SDIO_TYPE_DATA:
            h = SDIO_RX_DATA_HDR_LEN
        elif btype in (SDIO_TYPE_CTRL_RESP, SDIO_TYPE_TX_CFM, SDIO_TYPE_LOG):
            h = SDIO_RX_MSG_HDR_LEN
        else:
            res.error_offset = cur
            res.error_reason = f"unknown_type_0x{raw_btype:02x}"
            break
        step = align4(h + n)
        if rem < h or n > rem - h or step > rem:
            res.error_offset = cur
            res.error_reason = "truncated_block"
            break
        if btype != SDIO_TYPE_DATA:
            res.messages.append(SdioDecodedMsg(cur, btype, wire[cur + 4 : cur + 4 + n]))
            cur += step
            continue

        status = struct.unpack_from("<I", wire, cur + 0x24)[0]
        rx_flags = struct.unpack_from("<I", wire, cur + 0x30)[0]
        vif = (rx_flags >> 8) & 0xFF
        sta = (rx_flags >> 16) & 0xFF
        frame = wire[cur + h : cur + h + n]

        punt: str | None = None
        if status & 0x0380:  # PHY/FCS/addr mismatch bits 7/8/9
            punt = "rx_error"
        elif (rx_flags & 0x40) == 0:
            punt = "no_upload"
        elif rx_flags & 0x2F:  # bit0 A-MSDU, bit1 MPDU, bit2 4-addr, bit3 new peer, bit5 reorder
            punt = "rx_flags_slowpath"
        elif n < 24:
            punt = "short_80211"

        if punt is not None:
            res.frames.append(SdioDecodedFrame(cur, b"", b"", b"", b"", 0, vif, sta, punt_reason=punt))
            cur += step
            continue

        fc0, fc1 = frame[0], frame[1]
        ftype = (fc0 >> 2) & 0x03
        subtype = (fc0 >> 4) & 0x0F
        to_ds = bool(fc1 & 0x01)
        from_ds = bool(fc1 & 0x02)
        more_frag = bool(fc1 & 0x04)
        protected = bool(fc1 & 0x40)
        order = bool(fc1 & 0x80)
        seq_ctl = struct.unpack_from("<H", frame, 22)[0]
        frag_num = seq_ctl & 0x0F

        if ftype != 2 or (to_ds and from_ds) or more_frag or frag_num != 0:
            res.frames.append(SdioDecodedFrame(cur, b"", b"", b"", b"", 0, vif, sta, punt_reason="non_simple_data"))
            cur += step
            continue

        is_qos = bool(subtype & 0x08)
        hdr_len = 24 + (2 if is_qos else 0) + (4 if (is_qos and order) else 0)
        if is_qos and n >= 26 and (frame[24] & 0x80):
            res.frames.append(SdioDecodedFrame(cur, b"", b"", b"", b"", 0, vif, sta, punt_reason="amsdu"))
            cur += step
            continue

        sec_len = 8 if protected else 0
        if n < hdr_len + sec_len + 8:
            res.frames.append(SdioDecodedFrame(cur, b"", b"", b"", b"", 0, vif, sta, punt_reason="short_snap"))
            cur += step
            continue

        a1, a2, a3 = frame[4:10], frame[10:16], frame[16:22]
        if to_ds and not from_ds:
            da, sa = a3, a2
        elif not to_ds and from_ds:
            da, sa = a1, a3
        else:
            da, sa = a1, a2

        snap_off = hdr_len + sec_len
        if frame[snap_off : snap_off + 6] != bytes.fromhex("aaaa03000000"):
            res.frames.append(SdioDecodedFrame(cur, b"", b"", da, sa, 0, vif, sta, punt_reason="non_rfc1042"))
            cur += step
            continue

        etype = struct.unpack_from("!H", frame, snap_off + 6)[0]
        l3 = frame[snap_off + 8 :]
        eth = da + sa + struct.pack("!H", etype) + l3
        punt_r = None if etype == 0x0800 else f"ethertype_0x{etype:04x}"
        res.frames.append(SdioDecodedFrame(cur, eth, l3, da, sa, etype, vif, sta, punt_reason=punt_r))
        cur += step

    return res


@dataclass
class SdioTxFrameSpec:
    l3: bytes
    da: bytes
    sa: bytes
    ethertype: int = 0x0800
    hostid: int = 0
    ac: int = 0
    tid: int = 0
    vif_idx: int = 0
    staid: int = 0
    flags_ext: int = 0
    flags: int = 0


@dataclass
class SdioTxPackResult:
    profile: str
    valid_bytes: bytes
    bus_bytes: bytes
    frame_count: int
    adma_descs: int
    pad4_bytes: int
    bus_pad_bytes: int


def pack_sdio_tx_adma_aggregate(
    frames: Sequence[SdioTxFrameSpec],
    *,
    profile: str = "aic_d40l_adma",
    pad_to_512: bool = True,
) -> SdioTxPackResult:
    """Pack L3 frames into revised AIC ADMA TX aggregate:
    [SDIO 4B | Zero 4B | HostDesc 28B | L3 | pad4] * N + 512 B block tail pad.
    """
    prof = CHIP_PROFILES[profile]
    out = bytearray()
    pad4_total = 0
    adma_descs = 0
    for f in frames:
        l3_len = len(f.l3)
        raw_len = SDIO_TX_PREFIX_LEN + l3_len
        member_len = align4(raw_len)
        p4 = member_len - raw_len
        env_len = member_len - SDIO_TX_ENV_LEN  # excludes 4 B SDIO header itself
        if env_len > 0x0FFF:
            raise ValueError(f"SDIO TX member env_len {env_len} exceeds 12-bit envelope limit")
        env0 = env_len & 0xFF
        env1 = (env_len >> 8) & 0x0F
        env2 = 0x01
        env3 = crc8_poly07(bytes([env0, env1, env2])) if prof.use_crc8 else 0x00
        env = bytes([env0, env1, env2, env3])
        zero4 = b"\x00\x00\x00\x00"
        hostdesc = struct.pack(
            "<HHI6s6sHBBBBH",
            l3_len,
            f.flags_ext & 0xFFFF,
            f.hostid & 0xFFFFFFFF,
            f.da,
            f.sa,
            struct.unpack("<H", struct.pack("!H", f.ethertype))[0],
            f.ac & 0xFF,
            f.tid & 0xFF,
            f.vif_idx & 0xFF,
            f.staid & 0xFF,
            f.flags & 0xFFFF,
        )
        assert len(hostdesc) == SDIO_TX_HOSTDESC_LEN
        out += env + zero4 + hostdesc + f.l3 + (b"\x00" * p4)
        pad4_total += p4
        # 1 desc for 36 B prefix + 1 desc for L3/pad4 (or 3 if pad4 separate; 2 SG segs per frame in ADMA)
        adma_descs += 2

    valid_b = bytes(out)
    if pad_to_512 and len(valid_b) > 0:
        bus_len = align512(len(valid_b))
        bus_pad = bus_len - len(valid_b)
        bus_b = valid_b + (b"\x00" * bus_pad)
        if bus_pad > 0:
            adma_descs += 1
    else:
        bus_pad = 0
        bus_b = valid_b

    if adma_descs > prof.max_adma_descs:
        raise ValueError(f"ADMA descriptor count {adma_descs} exceeds limit {prof.max_adma_descs}")

    return SdioTxPackResult(
        profile=profile,
        valid_bytes=valid_b,
        bus_bytes=bus_b,
        frame_count=len(frames),
        adma_descs=adma_descs,
        pad4_bytes=pad4_total,
        bus_pad_bytes=bus_pad,
    )


@dataclass
class SdioDecodedTxFrame:
    offset: int
    member_len: int
    hostid: int
    da: bytes
    sa: bytes
    ethertype: int
    l3_bytes: bytes
    ac: int
    tid: int
    vif_idx: int
    staid: int


@dataclass
class SdioTxDecodeResult:
    frames: list[SdioDecodedTxFrame] = field(default_factory=list)
    error_offset: int | None = None
    error_reason: str | None = None


def decode_sdio_tx_adma_aggregate(wire: bytes, *, profile: str = "aic_d40l_adma") -> SdioTxDecodeResult:
    prof = CHIP_PROFILES[profile]
    res = SdioTxDecodeResult()
    total = len(wire)
    cur = 0
    while cur < total:
        rem = total - cur
        if rem < 4:
            res.error_offset = cur
            res.error_reason = "short_env"
            break
        env = wire[cur : cur + 4]
        if env == b"\x00\x00\x00\x00":
            # 512 B block tail zero pad
            if any(b != 0 for b in wire[cur:]):
                res.error_offset = cur
                res.error_reason = "nonzero_tail_pad"
            break
        env_len = env[0] | ((env[1] & 0x0F) << 8)
        if env[2] != 0x01:
            res.error_offset = cur
            res.error_reason = f"bad_env_type_0x{env[2]:02x}"
            break
        exp_b3 = crc8_poly07(env[:3]) if prof.use_crc8 else 0x00
        if env[3] != exp_b3:
            res.error_offset = cur
            res.error_reason = f"bad_env_byte3_0x{env[3]:02x}_exp_0x{exp_b3:02x}"
            break
        member_len = env_len + SDIO_TX_ENV_LEN
        if member_len < SDIO_TX_PREFIX_LEN or (member_len & 3) != 0 or member_len > rem:
            res.error_offset = cur
            res.error_reason = "bad_member_len"
            break
        if wire[cur + 4 : cur + 8] != b"\x00\x00\x00\x00":
            res.error_offset = cur
            res.error_reason = "nonzero_adma_zero4"
            break
        pkt_len, _fext, hostid, da, sa, etype_raw, ac, tid, vif, staid, _fl = struct.unpack_from(
            "<HHI6s6sHBBBBH", wire, cur + 8
        )
        etype = struct.unpack("!H", struct.pack("<H", etype_raw))[0]
        if align4(SDIO_TX_PREFIX_LEN + pkt_len) != member_len:
            res.error_offset = cur
            res.error_reason = "pkt_len_mismatch"
            break
        l3 = wire[cur + SDIO_TX_PREFIX_LEN : cur + SDIO_TX_PREFIX_LEN + pkt_len]
        res.frames.append(
            SdioDecodedTxFrame(cur, member_len, hostid, da, sa, etype, l3, ac, tid, vif, staid)
        )
        cur += member_len
    return res


def build_golden_sdio_vectors() -> dict:
    """Build & verify V0.9.5.2 SDIO RX 576 B and ADMA TX (DW + D40L) 436 B / 512 B golden vectors."""
    ip0 = tcp_packet("192.168.1.10", 50000, "198.51.100.10", 443, b"\x00" * 257)
    ip1 = tcp_packet("192.168.1.10", 50000, "198.51.100.10", 443, b"\x00" * 24)
    assert len(ip0) == 297 and len(ip1) == 64
    da = bytes.fromhex("020000000001")
    sa = bytes.fromhex("020000000010")

    # 1. RX 576 B Golden Vector (matches Doc 06 §2.3 & §4 SHA-256)
    f0 = build_80211_data_frame(ip0, da=da, sa=sa, qos=False, protected=False, sec_hdr_len=0)
    f1 = build_80211_data_frame(ip1, da=da, sa=sa, qos=True, protected=True, sec_hdr_len=8)
    rx_res = pack_sdio_rx_aggregate(
        [
            SdioRxBlockSpec(SDIO_TYPE_DATA, f0, status=0x00, rx_flags=0x40),
            SdioRxBlockSpec(SDIO_TYPE_TX_CFM, b"\x00" * 8),
            SdioRxBlockSpec(SDIO_TYPE_DATA, f1, status=0x0C, rx_flags=0x40),
        ],
        append_terminator=True,
        pad_to_512=True,
    )
    assert len(rx_res.valid_bytes) == 576
    assert len(rx_res.bus_bytes) == 1024
    rx_sha = hashlib.sha256(rx_res.valid_bytes).hexdigest()
    assert rx_sha == GOLDEN_SDIO_RX_576_SHA256, f"RX 576 B SHA mismatch: {rx_sha}"

    # 2. TX ADMA Golden Vectors (297 B + 64 B -> 436 B valid, 512 B bus) for both DW and D40L
    tx_specs = [
        SdioTxFrameSpec(ip0, da=sa, sa=da, ethertype=0x0800, hostid=1, vif_idx=0, staid=1),
        SdioTxFrameSpec(ip1, da=sa, sa=da, ethertype=0x0800, hostid=2, vif_idx=0, staid=1),
    ]
    tx_dw = pack_sdio_tx_adma_aggregate(tx_specs, profile="aic_dw_adma", pad_to_512=True)
    tx_d40l = pack_sdio_tx_adma_aggregate(tx_specs, profile="aic_d40l_adma", pad_to_512=True)
    assert len(tx_dw.valid_bytes) == 436 and len(tx_dw.bus_bytes) == 512
    assert len(tx_d40l.valid_bytes) == 436 and len(tx_d40l.bus_bytes) == 512
    assert tx_dw.valid_bytes[:4] == bytes.fromhex("4c010100")
    assert tx_d40l.valid_bytes[:4] == bytes.fromhex("4c01016e")

    return {
        "ips": (ip0, ip1),
        "rx_576": rx_res,
        "rx_576_sha256": rx_sha,
        "tx_dw": tx_dw,
        "tx_dw_sha256": hashlib.sha256(tx_dw.bus_bytes).hexdigest(),
        "tx_d40l": tx_d40l,
        "tx_d40l_sha256": hashlib.sha256(tx_d40l.bus_bytes).hexdigest(),
    }


def verify_sdio_golden_vectors() -> dict:
    g = build_golden_sdio_vectors()
    ip0, ip1 = g["ips"]

    # Decode RX 576 B & 1024 B bus-padded
    for wire in (g["rx_576"].valid_bytes, g["rx_576"].bus_bytes):
        dec = decode_sdio_rx_aggregate(wire)
        assert dec.error_offset is None
        assert len(dec.frames) == 2 and len(dec.messages) == 1
        assert dec.messages[0].msg_type == SDIO_TYPE_TX_CFM and len(dec.messages[0].body) == 8
        assert dec.frames[0].l3_bytes == ip0 and dec.frames[1].l3_bytes == ip1
        assert dec.frames[0].punt_reason is None and dec.frames[1].punt_reason is None

    # Decode TX DW & D40L
    for prof, pack_res in (("aic_dw_adma", g["tx_dw"]), ("aic_d40l_adma", g["tx_d40l"])):
        tdec = decode_sdio_tx_adma_aggregate(pack_res.bus_bytes, profile=prof)
        assert tdec.error_offset is None and len(tdec.frames) == 2
        assert tdec.frames[0].member_len == 336 and tdec.frames[1].member_len == 100
        assert tdec.frames[0].l3_bytes == ip0 and tdec.frames[1].l3_bytes == ip1
        assert tdec.frames[0].hostid == 1 and tdec.frames[1].hostid == 2

    # Negative: corrupted D40L CRC-8 must be rejected
    bad_crc = bytearray(g["tx_d40l"].bus_bytes)
    bad_crc[3] ^= 0xFF
    bad_dec = decode_sdio_tx_adma_aggregate(bytes(bad_crc), profile="aic_d40l_adma")
    assert bad_dec.error_offset == 0 and "bad_env_byte3" in (bad_dec.error_reason or "")

    # Negative: RX remaining 64 B with data n=32 (requires 92 B) -> stop without committing
    trunc_rx = struct.pack("<HBB", 32, SDIO_TYPE_DATA, 0) + b"\x00" * 60
    assert len(trunc_rx) == 64
    t_rx_dec = decode_sdio_rx_aggregate(trunc_rx)
    assert t_rx_dec.error_offset == 0 and len(t_rx_dec.frames) == 0

    # Positive (P1-5): RX 7-bit type mask (0x92 = 0x80 | 0x12 TX confirm)
    rx_0x92 = pack_sdio_rx_aggregate([SdioRxBlockSpec(0x92, b"\xAA" * 8)], append_terminator=True, pad_to_512=False)
    d92 = decode_sdio_rx_aggregate(rx_0x92.valid_bytes)
    assert d92.error_offset is None and len(d92.messages) == 1
    assert d92.messages[0].msg_type == SDIO_TYPE_TX_CFM and d92.messages[0].body == b"\xAA" * 8

    # Negative: RX unknown block type 0x7F -> stop
    unk_rx = struct.pack("<HBB", 8, 0x7F, 0) + b"\x00" * 12
    u_rx_dec = decode_sdio_rx_aggregate(unk_rx)
    assert u_rx_dec.error_offset == 0 and u_rx_dec.error_reason == "unknown_type_0x7f"

    # Negative: ADMA 136-descriptor limit (68 frames = 136 descs exact OK without tail pad; 68 frames + tail pad = 137 -> rejected)
    da = bytes.fromhex("020000000001")
    sa = bytes.fromhex("020000000010")
    specs_68 = [SdioTxFrameSpec(ip1, da=sa, sa=da, hostid=i + 1) for i in range(68)]
    p_no_pad = pack_sdio_tx_adma_aggregate(specs_68, profile="aic_d40l_adma", pad_to_512=False)
    assert p_no_pad.adma_descs == 136
    try:
        pack_sdio_tx_adma_aggregate(specs_68, profile="aic_d40l_adma", pad_to_512=True)
        raise AssertionError("Expected ADMA >136 descriptor rejection")
    except ValueError:
        pass

    return {
        "rx_576_sha256": g["rx_576_sha256"],
        "tx_dw_436_512_sha256": g["tx_dw_sha256"],
        "tx_d40l_436_512_sha256": g["tx_d40l_sha256"],
    }


if __name__ == "__main__":
    info = verify_sdio_golden_vectors()
    print(
        f"PASS [sdio_models.py] RX 576B ({info['rx_576_sha256'][:12]}...) + "
        f"TX DW (4C 01 01 00, 436B/512B) + TX D40L (4C 01 01 6E CRC-8, 436B/512B) + "
        f"ADMA 136-desc & negative guards OK!"
    )
