"""Windows network byte counters for the opt-in Steam session report."""

import ctypes as C
from functools import cache
from typing import NamedTuple


class InterfaceCounters(NamedTuple):
    sent: int
    received: int
    kind: str = "other"


_INTERFACE_TYPES = {6: "ethernet", 71: "wifi"}


class _Interface(C.Structure):
    # MIB_IF_ROW2 from the Windows SDK. The named padding fields occupy members
    # that the report never reads. Keep their native sizes and alignment.
    _fields_ = [
        ("luid", C.c_uint64),
        ("index", C.c_uint32),
        ("interface_guid", C.c_uint32 * 4),
        ("alias", C.c_uint16 * 257),
        ("description", C.c_uint16 * 257),
        ("physical_address_length", C.c_uint32),
        ("physical_address", C.c_ubyte * 32),
        ("permanent_address", C.c_ubyte * 32),
        ("mtu", C.c_uint32),
        ("interface_type", C.c_uint32),
        ("interface_properties", C.c_uint32 * 5),
        ("flags", C.c_ubyte),
        ("oper_status", C.c_uint32),
        ("admin_status", C.c_uint32),
        ("media_connect_state", C.c_uint32),
        ("network_guid", C.c_uint32 * 4),
        ("connection_type", C.c_uint32),
        ("link_speeds", C.c_uint64 * 2),
        ("received_bytes", C.c_uint64),
        ("other_receive_counters", C.c_uint64 * 8),
        ("sent_bytes", C.c_uint64),
        ("other_send_counters", C.c_uint64 * 8),
    ]


class _InterfaceTable(C.Structure):
    _fields_ = [("count", C.c_uint32), ("first", _Interface)]


@cache
def _bindings():
    try:
        library = C.WinDLL("iphlpapi.dll", winmode=0x800)  # LOAD_LIBRARY_SEARCH_SYSTEM32
        read, free = library.GetIfTable2, library.FreeMibTable
    except (AttributeError, OSError):
        return None
    read.argtypes = (C.POINTER(C.POINTER(_InterfaceTable)),)
    read.restype = C.c_uint32
    free.argtypes = (C.c_void_p,)
    free.restype = None
    return read, free


def byte_counters() -> dict[int, InterfaceCounters] | None:
    """Read sent and received octets for operational hardware interfaces."""
    if (bindings := _bindings()) is None:
        return None
    read, free = bindings
    table = C.POINTER(_InterfaceTable)()
    if read(C.byref(table)) != 0 or not table:
        return None
    try:
        first = table.contents
        rows = C.cast(C.byref(first, _InterfaceTable.first.offset), C.POINTER(_Interface))
        # IfOperStatusUp is 1. The low two flag bits identify hardware and
        # filter interfaces respectively. Ignore loopback and logical adapters.
        return {row.luid: InterfaceCounters(row.sent_bytes, row.received_bytes,
                                            _INTERFACE_TYPES.get(row.interface_type, "other"))
                for index in range(first.count)
                if (row := rows[index]).oper_status == 1 and row.flags & 3 == 1}
    finally:
        free(table)
