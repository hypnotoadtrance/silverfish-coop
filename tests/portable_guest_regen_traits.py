"""Check the stock healing inputs and actual detached guest healing in one private pair."""

import asyncio
import math

from live_multi_smoke import campaign_save_hashes, saved_hashes
from portable_guest_world_start import wait_resident_status
from tools.silverfish.control import current_status


async def verify_stock_guest_regen_traits(host, guest, pawn, probe):
    async def command(seat, action):
        return await probe(seat.bridge, "portable-guest-regen-traits", action)

    def saves():
        return (campaign_save_hashes(host.campaign),
                saved_hashes(host.profile / "Saved" / "SaveGames"),
                saved_hashes(guest.profile / "Saved" / "SaveGames"))

    def regeneration(frame):
        return frame.get("game", {}).get("native_guest_regen", {}).get(pawn, {})

    host_run = host.campaign / "run"
    checkpoints = saves()
    host_inputs = await command(host, "host-read")
    assert list(map(float, host_inputs.split(",")[:5])) == [1, 0, 0, 0, 0], host_inputs
    report = {}
    cases = (("neutral", 0, 0, 1.0, 0), ("gear", 74, 1, 1.3, 1),
             ("amplified", 75, 1, 1.6, 2), ("deamplified", 74, 1, 1.3, 1))
    for label, fatigue, equipped, boost, hunger in cases:
        previous = regeneration(await current_status(host_run)).get("pulses", 0)
        ceiling = float(await command(host, f"host-seed\t{pawn}\t{fatigue}\t{equipped}"))

        async with asyncio.timeout(16):
            while (observed := await command(guest, f"guest-read\t{fatigue}\t{equipped}")) == "pending":
                await asyncio.sleep(.2)
        boost_stock, hunger_stock, regen_count, hunger_count, attuned_count, amplification = map(float, observed.split(","))
        assert math.isclose(boost_stock, boost, abs_tol=1e-7) and hunger_stock == hunger, observed
        assert regen_count == hunger_count == attuned_count == equipped and amplification == int(fatigue >= 75), observed

        def proves_healing(frame):
            row = regeneration(frame)
            if (row.get("state") != "applied" or row["pulses"] <= previous
                    or not math.isclose(row["ceiling"], ceiling, abs_tol=1e-7)
                    or not 0 < row["health_after"] < ceiling - 1 or row["delay_before"] > 0
                    or not 0 < row["food_after"] <= row["food_before"] <= 100
                    or row["stim_before"] != 0 or row["stim_after"] != 0):
                return False
            healed = row["health_after"] - row["health_before"]
            scaled_seconds = row["pulse_seconds"] * boost / 50
            # Stock recomputes the rate as food drains inside the pulse's substeps.
            return row["food_after"] * scaled_seconds - 1e-7 <= healed <= row["food_before"] * scaled_seconds + 1e-7

        frame = await wait_resident_status(host_run, proves_healing, timeout=12)
        assert await command(host, "host-read") == host_inputs
        report[label] = {"fatigue": fatigue, "boost": boost_stock, "hunger": int(hunger_stock),
                         "amplification": int(amplification), "host_pulse": regeneration(frame)}
    assert saves() == checkpoints
    return {"stock_guest_regen_traits": {"phases": report, "host_traits_unchanged": True,
                                         "save_hashes_unchanged": True}}
