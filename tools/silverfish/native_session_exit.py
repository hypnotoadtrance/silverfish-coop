"""Route a qualified stock Pause exit through the embedded role worker."""

from contextlib import suppress
import time
import uuid

from .embedded_engine import owns_session_bridge


GUEST_LEFT_OFFLINE = "guest_left_offline"
ORDERLY_REASONS = ("guest_left", GUEST_LEFT_OFFLINE, "host_session_ended")
HOST_INTERRUPTED = "host_session_interrupted"
HOST_UNREACHABLE = "host_unreachable"
GUEST_HOST_END_REASONS = frozenset(("host_session_ended", HOST_INTERRUPTED, HOST_UNREACHABLE))
GUEST_TITLE_RETRY_EXHAUSTED = "guest_title_retry_exhausted"
GUEST_INITIAL_ATTACHMENT_FAILED = "native_guest_initial_attachment_failed"
GUEST_REJOIN_REASONS = frozenset((HOST_UNREACHABLE, GUEST_TITLE_RETRY_EXHAUSTED, GUEST_INITIAL_ATTACHMENT_FAILED))
HOST_RETURNED_TO_TITLE = "host_returned_to_title"
HOST_SESSION_FAILED = "host_session_failed"
HOST_CHECKPOINT_UNSAFE = "native_checkpoint_unsafe"
HOST_RECOVERY_REASONS = frozenset((HOST_RETURNED_TO_TITLE, HOST_SESSION_FAILED, HOST_CHECKPOINT_UNSAFE))
RECOVERY_REASONS = HOST_RECOVERY_REASONS | GUEST_REJOIN_REASONS | {HOST_INTERRUPTED}
OFFER_SECONDS = 5
OFFER_RETIRED = -1


class PauseExit:
    """Dispatch one native press through the serialized role loop."""

    def __init__(self, bridge, control, role: str, *, engine, clock=time.monotonic):
        local = bridge.local_bridge
        if (role not in {"host", "guest"} or local is None or not local.has_pause_exit
                or not owns_session_bridge(bridge.directory, control.run, engine)):
            raise ValueError("The Pause exit must belong to the active embedded co-op role")
        self._local, self._control, self._clock = local, control, clock
        self._role = 1 if role == "host" else 2
        self._scope = self._token = None
        self._expires = 0

    def active_token(self) -> str | None:
        return self._token if self._clock() < self._expires else None

    def close(self):
        if self._token is not None:
            self._local.offer_pause_exit(None, 0)
        self._scope = self._token = None
        self._expires = 0

    async def poll(self, scope: tuple[str, ...] | None, finish):
        if scope is None:
            self.close()
            return

        # Drain a press from the current scene before replacing an expired offer.
        # The native bridge only queues a press while its lease is live.
        request = None
        if scope == self._scope:
            request = self._local.take_pause_exit(self._token.encode("ascii"), self._role)
        if request is None:
            now = self._clock()
            if scope != self._scope or now >= self._expires:
                self.close()
                self._scope, self._token = scope, uuid.uuid4().hex
            if now + 2 >= self._expires:
                result = self._local.offer_pause_exit(self._token.encode("ascii"), self._role)
                if result == OFFER_RETIRED:
                    self._token, self._expires = uuid.uuid4().hex, 0
                    result = self._local.offer_pause_exit(self._token.encode("ascii"), self._role)
                if result == 1:
                    self._expires = now + OFFER_SECONDS
            return

        serial, reason = request
        operation = uuid.uuid5(uuid.UUID(hex=self._token), str(serial)).hex
        try:
            receipt = await finish(operation)
        except (OSError, ValueError, RuntimeError) as error:
            status, event = "error", {"error": str(error)}
            self.close()
        else:
            status, event = "ok", {"receipt": receipt}
        with suppress(OSError):
            self._control.event("stock_pause_exit", reason=reason, operation_id=operation, result=status, **event)
