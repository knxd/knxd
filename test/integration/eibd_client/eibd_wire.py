"""eibd client wire protocol (TCP port 6720, the `knxd_tcp` server), for black-box tests.

The protocol of the C client library (EIBConnection): every message is a big-endian
2-byte length of the following data, then the message: a 2-byte type (`EIBTYPE`)
followed by type-specific data. Written from `src/client/c/` and `src/include/eibtypes.h`;
it shares no code with knxd.
"""

from __future__ import annotations

import struct

# Message types, from eibtypes.h.
EIB_OPEN_VBUSMONITOR = 0x0012
EIB_BUSMONITOR_PACKET = 0x0014
EIB_OPEN_T_CONNECTION = 0x0020
EIB_OPEN_T_INDIVIDUAL = 0x0021
EIB_OPEN_T_GROUP = 0x0022
EIB_OPEN_T_BROADCAST = 0x0023
EIB_OPEN_T_TPDU = 0x0024
EIB_APDU_PACKET = 0x0025
EIB_OPEN_GROUPCON = 0x0026
EIB_GROUP_PACKET = 0x0027

# Rejection reply, from eibtypes.h.
EIB_INVALID_REQUEST = 0x0000

# A 6-bit A_GroupValue_Write of 1 to group 1/2/3, as a valid control APDU.
GROUP_WRITE_1 = bytes([0x00, 0x81])


def message(service: int, body: bytes = b"") -> bytes:
    """One framed eibd client message: length of type+body, then type, then body."""
    return struct.pack(">H", len(body) + 2) + struct.pack(">H", service) + body


def open_group_socket(group: int = 0x0A03, write_only: bool = False) -> bytes:
    """OPEN_GROUPCON (0x0026) for a group address, optionally write-only."""
    return message(EIB_OPEN_GROUPCON, struct.pack(">H", group) + bytes([0xFF if write_only else 0]))


def open_socket(service: int, address: int = 0x0A03, write_only: bool = False) -> bytes:
    """An open-* request with an address and a write-only flag (0x0021..0x0024)."""
    return message(service, struct.pack(">H", address) + bytes([0xFF if write_only else 0]))
