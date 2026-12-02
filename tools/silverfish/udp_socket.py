"""Configure shared UDP listeners on Windows."""

import ctypes
import logging
import sys
from functools import lru_cache


_SIO_UDP_CONNRESET = 0x9800000C
_LOAD_LIBRARY_SEARCH_SYSTEM32 = 0x800
_DWORD = ctypes.c_uint32
_LOG = logging.getLogger(__name__)


@lru_cache(maxsize=1)
def _winsock():
    library = ctypes.WinDLL("ws2_32.dll", winmode=_LOAD_LIBRARY_SEARCH_SYSTEM32)
    ioctl = library.WSAIoctl
    ioctl.argtypes = (ctypes.c_size_t, _DWORD, ctypes.c_void_p, _DWORD, ctypes.c_void_p, _DWORD,
                      ctypes.POINTER(_DWORD), ctypes.c_void_p, ctypes.c_void_p)
    ioctl.restype = ctypes.c_int
    return ioctl, library.WSAGetLastError


def ignore_peer_resets(transport) -> None:
    """Keep an unreachable peer from stopping the shared Proactor reader."""
    if sys.platform != "win32":
        return
    sock = transport.get_extra_info("socket")
    if sock is None:
        return
    ioctl, last_error = _winsock()
    disabled = ctypes.c_int32(0)
    returned = _DWORD()
    if ioctl(sock.fileno(), _SIO_UDP_CONNRESET, ctypes.byref(disabled), ctypes.sizeof(disabled),
             None, 0, ctypes.byref(returned), None, None) != 0:
        _LOG.warning("Could not disable Windows UDP reset reports on shared listener, Winsock error %s", last_error())
