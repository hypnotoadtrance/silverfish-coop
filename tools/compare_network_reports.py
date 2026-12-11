"""Compare recorded co-op report windows around one observed spike."""

import argparse
from datetime import datetime, timezone
import json
from pathlib import Path


START = "started_unix_ms"
END = "ended_unix_ms"
CONTEXT = ("map", "lobby_members")
METRICS = {
    "adapter": "adapter_peak_received_bytes",
    "steam": "steam_received_bytes",
    "quic": "quic_received_bytes",
    "frame": "longest_frame_us",
    "heartbeat": "gameplay_heartbeat_max_rtt_us",
    "interaction": "guest_interaction_round_trip_max_us",
}
BYTE_FIELDS = ("adapter_peak_received_bytes", "steam_received_bytes", "sdk_received_bytes", "quic_received_bytes")


def utc_timestamp(value):
    try:
        timestamp = datetime.fromisoformat(value)
        if timestamp.utcoffset() is None:
            raise ValueError
        return round(timestamp.timestamp() * 1000)
    except (ValueError, OSError, OverflowError) as error:
        raise argparse.ArgumentTypeError("use an ISO 8601 timestamp with a UTC offset") from error


def read_report(path):
    report = json.loads(path.read_text(encoding="utf-8-sig"))
    if not isinstance(report, dict) or report.get("measurement") != "silverfish_steam_message_bytes":
        raise ValueError(f"{path} is not a Silverfish network report")
    try:
        timeline = report["sample_timeline"]
        columns = timeline["columns"]
        if not {START, END, *CONTEXT}.issubset(columns) or len(set(columns)) != len(columns):
            raise ValueError
        windows = [dict(zip(columns, row, strict=True)) for row in timeline["intervals"]]
        for row in windows:
            if type(row[START]) is not int or type(row[END]) is not int or row[START] >= row[END]:
                raise ValueError
    except (KeyError, TypeError, ValueError) as error:
        raise ValueError(f"{path} has an invalid sample timeline") from error
    return path, report, windows


def context(window):
    return tuple(window[field] for field in CONTEXT)


def overlap(window, reference):
    return max(0, min(window[END], reference[END]) - max(window[START], reference[START]))


def value(window, field):
    sample = window.get(field)
    if type(sample) is not int or sample < 0:
        return None
    return round(sample * 8000 / (window[END] - window[START])) if field in BYTE_FIELDS else sample


def utc_display(milliseconds):
    return datetime.fromtimestamp(milliseconds / 1000, timezone.utc).isoformat(timespec="milliseconds")


def comparison(reports, at, metric):
    _, _, windows = reports[0]
    field = METRICS[metric]
    if at is None:
        reference = max((row for row in windows if value(row, field) is not None),
                        key=lambda row: value(row, field), default=None)
        if reference is None:
            raise ValueError(f"the first report has no {metric} samples")
    else:
        reference = next((row for row in windows if row[START] <= at < row[END]), None)
        if reference is None:
            raise ValueError("the first report has no window covering the requested time")

    area, members = context(reference)
    rows = []
    for index, (path, report, windows) in enumerate(reports):
        if index == 0:
            match = reference
        elif area is None or members is None:
            match = None
        else:
            match = max((row for row in windows
                         if context(row) == (area, members) and overlap(row, reference)
                         and (at is None or row[START] <= at < row[END])),
                        key=lambda row: overlap(row, reference), default=None)
        entry = {"report": str(path), "role": report.get("role"), "version": report.get("version"),
                 "omitted_intervals": report["sample_timeline"].get("omitted_intervals")}
        if match is None:
            entry["status"] = ("reference_map_or_lobby_size_unavailable" if area is None or members is None
                               else "no_matching_window")
        else:
            entry.update(window=match, overlap_ms=overlap(match, reference),
                         receive_bps={column.removesuffix("_bytes"): value(match, column) for column in BYTE_FIELDS})
        rows.append(entry)
    return {"reference_started_utc": utc_display(reference[START]), "reference_ended_utc": utc_display(reference[END]),
            "selected_by": "reported_time" if at is not None else metric, "reports": rows}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reports", type=Path, nargs="+", help="Reference report first, then host or guest reports")
    selection = parser.add_mutually_exclusive_group()
    selection.add_argument("--at", type=utc_timestamp, help="Select the sample containing this ISO 8601 time with offset")
    selection.add_argument("--peak", choices=METRICS, default="adapter", help="Select a peak in the reference report")
    args = parser.parse_args()
    try:
        result = comparison([read_report(path) for path in args.reports], args.at, args.peak)
    except (OSError, ValueError, OverflowError) as error:
        parser.error(str(error))
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
