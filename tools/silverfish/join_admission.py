"""Recognized gameplay admission refusals for Direct IP and Steam joins."""

ENROLLMENT_PENDING = "native_enrollment_pending"
ENROLLMENT_WAIT = 45.0
CHECKPOINT_PENDING = "checkpoint_in_progress"
CHECKPOINT_WAIT = 25.0
HOST_MAP_UNAVAILABLE = "host_map_unavailable"
HOST_MAP_UNCONFIRMED = "host_map_unconfirmed"
HOST_MAP_REFUSALS = frozenset((HOST_MAP_UNAVAILABLE, HOST_MAP_UNCONFIRMED))

REFUSAL_MESSAGES = {
    "host_unavailable": "The host's campaign is unavailable. Join again after the host reopens it.",
    HOST_MAP_UNAVAILABLE: "The host's map is unavailable on this PC. Install the same map and content mods as the host, then rejoin.",
    HOST_MAP_UNCONFIRMED: "Could not check the host's map. Wait for your game to finish loading, then try joining again.",
    "travel_in_progress": "The party is changing maps. Join again after it arrives.",
    CHECKPOINT_PENDING: "The host is saving the campaign. Try again shortly.",
    "wipe_in_progress": "The party is recovering from a wipe. Join again after they respawn.",
    "party_full": "The campaign is full. Join again when a slot opens.",
    "slot_reserved": "The last slot is reserved for a disconnected player. Try again shortly.",
    "guest_already_connected": "The host still sees your previous connection. Try again shortly.",
    "native_runtime_retiring": "The host is still clearing your previous connection. Try again shortly.",
    "previous_pawn_still_present": "Your previous character is still in the session. Try again shortly.",
    ENROLLMENT_PENDING: "The host is still assigning player slots. Try again shortly.",
    "native_roster_unavailable": "The host could not assign you a player slot. Try again shortly.",
    "guest_or_character_unavailable": "The host could not find your selected character. Reopen the character list.",
    "direct_enrollment_required": "Your connection to this host has expired. Reopen Join to connect again.",
    "incompatible_game_or_protocol": "The host and guest builds are incompatible. Install the same build on both PCs.",
}


class JoinRefused(RuntimeError):
    def __init__(self, reason: object):
        self.reason = reason if isinstance(reason, str) and reason in REFUSAL_MESSAGES else None
        super().__init__(REFUSAL_MESSAGES.get(self.reason, "Host declined admission"))
