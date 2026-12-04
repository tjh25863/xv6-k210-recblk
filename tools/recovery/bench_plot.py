#!/usr/bin/env python3
"""Export measured RecBlk comparisons from completed run.py evidence."""

import argparse
import csv
from html import escape
import json
import math
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


def events(directory, manifest, case):
    if manifest.get("cases", {}).get(case, {}).get("status") != "PASS":
        return []
    with (directory / case / "events.jsonl").open(encoding="utf-8") as handle:
        return [json.loads(line) for line in handle]


def grouped(records, name):
    return [item for item in records if item["event"] == name]


def percentile(samples, p):
    return sorted(samples)[max(0, math.ceil(len(samples) * p) - 1)]


def controls(meta, records):
    inputs = grouped(records, "HOST_DISK_INPUT")[0]
    fields = [meta[field] for field in ("cpus", "ram_mb", "seed", "qemu_version", "cache", "transport")]
    return json.dumps(fields + [inputs["fat_sha256"], inputs["rec_sha256"]], ensure_ascii=False)


def collect(directory, meta):
    run = meta["run_id"]
    records = events(directory, meta, "F00")
    for window in grouped(records, "HOST_IO_WINDOW"):
        layout = window["layout"]
        measured = [sample for sample in grouped(records, "HOST_IO_SAMPLE") if sample["layout"] == layout]
        if not measured:
            continue
        elapsed = [sample["elapsed_us"] for sample in measured]
        seconds = window["elapsed_ns"] / 1e9
        yield dict(group="Ctrl-1", variant=meta.get("variant", "user"), run_id=run,
                   controls=controls(meta, records), layout=layout, sample_count=len(measured),
                   p50_us=percentile(elapsed, 0.50), p95_us=percentile(elapsed, 0.95),
                   p99_us=percentile(elapsed, 0.99),
                   wall_throughput_Bps=round(sum(sample["logical_bytes"] for sample in measured) / seconds, 2),
                   qemu_cpu_seconds=window["cpu_seconds"])
    if records := events(directory, meta, "F02"):
        freezes = grouped(records, "GUEST_FREEZE")
        replays = grouped(records, "GUEST_REPLAY")
        completions = grouped(records, "GUEST_COMPLETE")
        ready = grouped(records, "GUEST_READY")
        holds = grouped(records, "HOST_INFLIGHT")
        if freezes and ready and holds:
            fault = freezes[0]
            recovery = next((event for event in ready if event["dev_id"] == fault["dev_id"]
                             and event["epoch"] > fault["epoch"]), None)
            if recovery:
                yield dict(group="Ctrl-2", variant=meta.get("strategy", "replay"), run_id=run,
                           controls=controls(meta, records), lba=holds[0]["lba"], bytes=holds[0]["length"],
                           recovery_ms=round(
                               (recovery["capture_ns"] - fault["capture_ns"]) / 1e6, 3),
                           transparent_completion=int(bool(replays and completions)),
                           manual_interventions=len(grouped(records, "HOST_MANUAL_RECOVER")))
    if records := events(directory, meta, "F05"):
        checks = grouped(records, "HOST_IMAGECHECK")
        retries = grouped(records, "HOST_RECFS_RETRY")
        flushes = grouped(records, "HOST_RECFS_APPEND_FLUSH")
        if checks and retries:
            report = checks[-1]["report"]
            yield dict(group="Ctrl-3", variant=meta.get("receipts", "persistent"), run_id=run,
                       controls=controls(meta, records), committed_records=report["count"],
                       duplicate_key_count=len(report.get("duplicate_keys", [])),
                       recovered_original_receipt=int(retries[-1]["original_receipt"]),
                       cold_retry_ms=round(retries[-1]["elapsed_ns"] / 1e6, 3),
                       commit_backend_flush_ms=round(sum(flushes[0]["durations_ns"]) / 1e6, 3)
                       if flushes else None)


CHARTS = {
    "Ctrl-1": ("VirtIO driver latency", "p95_us", "microseconds", ("kernel", "user")),
    "Ctrl-2": ("Recovery window after freeze", "recovery_ms", "milliseconds", ("manual", "discard", "replay")),
    "Ctrl-3": ("Committed effects after a lost reply", "committed_records", "records", ("disabled", "persistent")),
}


def chart(path, group, rows):
    title, metric, units, expected = CHARTS[group]
    comparisons = {}
    for row in rows:
        key = (row["controls"], row.get("layout"), row.get("sample_count"),
               row.get("lba"), row.get("bytes"))
        comparisons.setdefault(key, {}).setdefault(row["variant"], []).append(row)
    matched = [(key, variants) for key, variants in comparisons.items() if set(expected) <= variants.keys()]
    usable = matched or list(comparisons.items())
    series = []
    for index, (key, variants) in enumerate(usable, 1):
        layout = key[1]
        for name, subset in variants.items():
            values = [row[metric] for row in subset]
            label = " · ".join(str(item) for item in (layout, name, f"group {index}") if item)
            series.append((label, sum(values) / len(values)))
    status = "Matched configurations" if matched else (
        "Observed arms only. Matched controls are unavailable." if series else "No verified measurements available.")
    height = max(218, 115 + 35 * len(series))
    longest = max((value for _, value in series), default=1) or 1
    svg = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 920 {height}" role="img">',
           f"<title>{escape(title)}</title>", f'<rect width="920" height="{height}" fill="#f7fafc"/>',
           '<g font-family="sans-serif" fill="#143047">',
           f'<text x="32" y="43" font-size="26" font-weight="bold">{escape(title)}</text>',
           f'<text x="32" y="72" font-size="15">{escape(status)}</text>']
    for index, (label, value) in enumerate(series):
        y = 104 + 35 * index
        width = 438 * value / longest
        svg.extend([f'<text x="32" y="{y + 15}" font-size="14">{escape(label)}</text>',
                    f'<rect x="246" y="{y}" width="{width:.2f}" height="21" fill="#127d75"/>',
                    f'<text x="{258 + width:.2f}" y="{y + 15}" font-size="14">{value:.3g} {units}</text>'])
    svg.append("</g></svg>")
    path.write_text("\n".join(svg) + "\n", encoding="utf-8")
    return bool(matched)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    selection = parser.add_mutually_exclusive_group()
    selection.add_argument("--all", action="store_true", help="export all three groups")
    selection.add_argument("--group", choices=tuple(CHARTS), help="export only this group")
    parser.add_argument("--evidence", type=Path, default=ROOT / "recovery-runs")
    parser.add_argument("--output", type=Path, default=ROOT / "recovery-runs" / "benchmarks")
    args = parser.parse_args()
    args.output.mkdir(exist_ok=True, parents=True)
    rows = []
    for manifest in sorted(args.evidence.rglob("run.json")):
        meta = json.loads(manifest.read_text(encoding="utf-8"))
        rows.extend(collect(manifest.parent, meta))
    coverage = {}
    for group in (args.group,) if args.group else CHARTS:
        subset = [row for row in rows if row["group"] == group]
        fields = list(dict.fromkeys(key for row in subset for key in row)) or ["group", "variant", "run_id"]
        with (args.output / f"{group}.csv").open("w", encoding="utf-8", newline="") as handle:
            writer = csv.DictWriter(handle, fieldnames=fields)
            writer.writeheader()
            writer.writerows(subset)
        paired = chart(args.output / f"{group}.svg", group, subset)
        coverage[group] = {"rows": len(subset), "variants": sorted({row["variant"] for row in subset}),
                           "matched_control": paired}
    (args.output / "coverage.json").write_text(json.dumps(coverage, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(coverage, indent=2))
    return 0 if any(row["rows"] for row in coverage.values()) else 1


if __name__ == "__main__":
    raise SystemExit(main())
