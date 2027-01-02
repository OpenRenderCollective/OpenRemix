#!/usr/bin/env python3
"""Reads OpenRemix's performance log (docs/features/performance-log.md).

    performance_log.py explain LOG              in plain words
    performance_log.py summary LOG              the figures
    performance_log.py compare BEFORE AFTER     what changed, and what is only noise
    performance_log.py html LOG [PAGE]          one page with the frame times

--section NAME reads only the part that the host marked so, --skip SECONDS
leaves out the reports that began before. Needs Python 3.9 and nothing else.
"""
import argparse
import html
import json
import math
import re
import sys
from collections import defaultdict
from pathlib import Path

FORMAT = 1
ROW = re.compile(r"^\[(\d\d):(\d\d):(\d\d)\.(\d{3})\] \[(\w+)\] ?(.*)$")
VALUE = re.compile(r'([A-Za-z]\w*)=("(?:[^"\\]|\\.)*"|\S*)')
CARD = "the card"


class LogError(Exception):
    """What is wrong with the file, or with the question, in words."""


class Row:
    """One line: its tag, when, and its values. An unknown tag or key does no harm."""

    def __init__(self, tag, seconds, text):
        self.tag, self.seconds, self.text = tag, seconds, text
        self.values = {}
        for key, value in VALUE.findall(text):
            self.values[key] = re.sub(r"\\(.)", r"\1", value[1:-1]) if value.startswith('"') else value

    def number(self, key):
        """None for what was not measured."""
        try:
            return float(self.values[key])
        except (KeyError, ValueError):
            return None

    def __getitem__(self, key):
        return self.values.get(key, "")


class Report:
    def __init__(self, row, rows):
        self.head, self.rows = row, rows  # with the slow frames written since the report before
        self.began = row.seconds - (row.number("seconds") or 0)
        self.seconds = row.number("seconds") or 0
        self.times = [float(t) for r in self.of("Times") for t in r["ms"].split()]

    def of(self, tag):
        return [row for row in self.rows if row.tag == tag]

    def one(self, tag, **values):
        for row in self.of(tag):
            if all(row[key] == value for key, value in values.items()):
                return row
        return Row(tag, 0, "")


class Log:
    """A log, or of it the reports that were asked for."""

    def __init__(self, text, name="the log", section=None, skip=0):
        self.name = name
        rows, day, last = [], 0, 0
        for line in text.splitlines():
            match = ROW.match(line.rstrip())
            if not match:
                continue
            h, m, s, ms = (int(part) for part in match.groups()[:4])
            seconds = h * 3600 + m * 60 + s + ms / 1000
            day += 86400 if seconds < last - 43200 else 0  # past midnight
            last = seconds
            rows.append(Row(match.group(5), seconds + day, match.group(6)))
        heads = [row for row in rows if row.tag == "Log"]
        if not heads:
            raise LogError(f"{name} is not a performance log of OpenRemix, or one from before its format had a number")
        if (heads[0].number("format") or 0) > FORMAT:
            raise LogError(f"{name} has format {heads[0]['format']}, this tool knows {FORMAT}: use the one of that build")
        self.head, self.rows = heads[0], rows
        self.began = rows[0].seconds
        self.unfinished = rows[-1] if rows[-1].tag == "Now" else None
        reports, since = [], []
        for row in rows:
            if row.tag == "Report":
                reports.append([row, since])
                since = []
            elif row.tag in REPORT_ROWS and reports:
                reports[-1][1].append(row)
            else:
                since.append(row)
        reports = [Report(*report) for report in reports]
        self.sections = list(dict.fromkeys(report.head["section"] for report in reports if report.head["section"]))
        if section is not None and section not in self.sections:
            raise LogError(f"{name} has no section \"{section}\"" +
                           (": it has " + ", ".join(self.sections) if self.sections else " or any other"))
        self.reports = [report for report in reports if (section is None or report.head["section"] == section) and
                        report.began >= self.began + skip - .5]
        if not any(report.times for report in self.reports):
            raise LogError(f"{name} has no report with pictures in it" +
                           (" in that part" if section is not None or skip else ": it ended too early"))
        self.seconds = sum(report.seconds for report in self.reports)
        self.times = [time for report in self.reports for time in report.times]

    def of(self, tag):
        return [row for report in self.reports for row in report.of(tag)]

    def last(self, tag):
        """The newest one before the end of what was asked for."""
        end = self.reports[-1].head.seconds + 1
        found = [row for row in self.rows if row.tag == tag and row.seconds <= end]
        return found[-1] if found else Row(tag, 0, "")

    def settings(self):
        """What was not at its default at the end."""
        end, settings = self.reports[-1].head.seconds, {}
        for row in self.rows:
            # The row of a change stands after the report that it ended.
            if row.tag == "Log":
                settings = {} if not row["part"] else settings
            elif row.tag == "Setting" and (row.seconds < end or not row["was"]):
                settings[row["name"]] = row["value"]
        return {name: value for name, value in settings.items() if value != "its default"}

    def count(self, key):
        return int(sum(report.one("Frames").number(key) or 0 for report in self.reports))

    def mean(self, value, weight):
        """Over the reports; value and weight of one. None: not measured in any."""
        sum_, weights = 0, 0
        for report in self.reports:
            v, w = value(report), weight(report)
            if v is not None and w:
                sum_, weights = sum_ + v * w, weights + w
        return sum_ / weights if weights else None

    def frame_mean(self, tag, key, **values):
        return self.mean(lambda report: report.one(tag, **values).number(key),
                         lambda report: report.one("Frames").number("rendered"))

    def table(self, tag, name, key="ms", weight=None, **values):
        """{name: mean} over the reports. A row that one lacks was 0 in it, or
        among its smaller ones, so the sum stays what it was."""
        weight = weight or (lambda report: report.one("Frames").number("rendered"))
        with_it = [report for report in self.reports if report.of(tag)]
        sums, weights = defaultdict(float), sum(weight(report) or 0 for report in with_it)
        for report in with_it:
            for row in report.of(tag):
                if all(row[k] == v for k, v in values.items()) and row.number(key) is not None:
                    sums[name(row)] += row.number(key) * (weight(report) or 0)
        table = {name_: sum_ / weights for name_, sum_ in sums.items()} if weights else {}
        return dict(sorted(table.items(), key=lambda item: -item[1]))

    def passes(self):
        return self.table("Pass", lambda row: row["name"],
                          weight=lambda report: report.one("Passes").number("timedFrames"))

    def parts(self, thread):
        return self.table("Part", lambda row: row["path"], thread=thread)

    def limits(self):
        """{what: share of the time}"""
        seconds = defaultdict(float)
        for report in self.reports:
            seconds[report.one("Limit")["by"] or "n/a"] += report.seconds
        return {by: s / max(self.seconds, 1e-9) for by, s in sorted(seconds.items(), key=lambda item: -item[1])}

    def causes(self):
        """{cause: [frames, ms lost]}, the costliest first"""
        causes = defaultdict(lambda: [0, 0.])
        for row in self.of("Cause"):
            causes[row["cause"]][0] += int(row.number("frames") or 0)
            causes[row["cause"]][1] += row.number("lostMs") or 0
        return dict(sorted(((c, v) for c, v in causes.items() if v[0]), key=lambda item: -item[1][1]))

    def highest(self, key):
        values = [row.number(key) for row in self.of("Memory")]
        return max((value for value in values if value is not None), default=None)


# The rows that follow a report. The others stand where things happened.
REPORT_ROWS = set("Frames Limit Card Thread Part Count PartsNotRecorded Beside Cause Group GroupPart GroupCount Passes "
                  "Pass Gap Call Scene Memory Times".split())


def read(path, section=None, skip=0):
    try:
        text = Path(path).read_text(encoding="utf-8", errors="replace")
    except OSError as error:
        raise LogError(f"{path} cannot be read: {error.strerror}") from None
    return Log(text, Path(path).name, section, skip)


def figures(times):
    """As the log counts them: every frame, the slowest as means of whole frames."""
    ordered = sorted(times)
    at = lambda q: ordered[min(len(ordered) - 1, int(q * len(ordered)))]
    slowest = lambda share: mean(ordered[-max(1, len(ordered) * share // 100):])
    return {"mean": mean(ordered), "median": at(.5), "slowest 5 %": slowest(5), "slowest 1 %": slowest(1),
            "longest": ordered[-1]}


def mean(values):
    return sum(values) / len(values)


def ms(value):
    return "n/a" if value is None else f"{value:.2f}"


def percent(share):
    return "n/a" if share is None else f"{100 * share:.0f} %"


def duration(seconds):
    return f"{seconds:.0f} s" if seconds < 120 else f"{int(seconds // 60)} min {int(seconds % 60)} s"


def picture_text(picture):
    text = f"{picture['renderer']}, {picture['rendered']}"
    if picture["shown"] != picture["rendered"]:
        text += f" shown at {picture['shown']}"
    text += f", {picture['upscaler']}" + (f" ({picture['quality']})" if picture["quality"] not in ("", "none") else "")
    generated = picture.number("generatedPerFrame")
    if generated:
        text += f", {generated:.0f} generated after each"
    return text + f", V-Sync {picture['vsync']}, low latency mode {picture['lowLatency']}"


def depth(path):
    return path.count(" > ")


def tree(parts):
    """The parts in the order of a tree, each list with its largest first."""
    def put(above, level):
        for path, value in parts.items():
            if depth(path) == level and path.startswith(above):
                yield path, value
                yield from put(path + " > ", level + 1)
    return list(put("", 0))


def summary(log):
    out = []
    say = out.append
    device, system = log.last("Device"), log.last("System")
    say(f"{log.name}: {duration(log.seconds)} in {len(log.reports)} reports, {log.head['date']}, "
        f"OpenRemix {log.head['openremix']}, level {log.reports[-1].head['level']}")
    say(f"  {device['card'] or 'card n/a'}, driver {device['driver'] or 'n/a'}, {system['processorThreads'] or 'n/a'} "
        f"processor threads")
    pictures = list(dict.fromkeys(picture_text(row) for row in log.of("Picture"))) or [picture_text(log.last("Picture"))]
    for picture in pictures:
        say("  " + picture)
    settings = log.settings()
    say(f"  settings not at their defaults: {len(settings)}" +
        ("" if len(settings) > 12 else "".join(f"\n    {name} = {value}" for name, value in settings.items())))
    if log.unfinished:
        say("  The log has no end: the program ended without a word, or it still runs.")

    f = figures(log.times)
    rendered, generated = log.count("rendered"), log.count("generated")
    say(f"\nFrames: {rendered} rendered, {rendered / log.seconds:.1f} a second" +
        (f", {(rendered + generated) / log.seconds:.1f} shown with {generated} generated ones" if generated else ""))
    for name, value in f.items():
        say(f"  {name:<14}{value:9.2f} ms  {1000 / max(value, .01):7.1f} fps")
    repeated = log.count("repeatedWhilePreparing")
    if repeated:
        say(f"  While shaders were prepared, the last picture was shown again {repeated} times.")

    say("\nWhat held the frame rate back:")
    for by, share in log.limits().items():
        say(f"  {percent(share):>5} of the time: {by}")
    busy = log.frame_mean("Limit", "cardHadWorkPercent")
    say(f"\nCard, ms a frame: {ms(log.mean(lambda r: r.one('Card', time='had work').number('ms'), lambda r: r.one('Card', time='had work').number('frames')))} "
        f"with work, {ms(log.frame_mean('Limit', 'cardIdleMs'))} without; it had work {percent(busy and busy / 100)} of the time")
    passes = log.passes()
    if passes:
        whole = sum(passes.values())
        cost = log.mean(lambda r: r.one("Passes").number("timersCostMs"), lambda r: r.one("Passes").number("timedFrames"))
        for name, value in list(passes.items())[:15]:
            say(f"  {value:8.3f}  {percent(value / max(whole, 1e-9)):>5}  {name}")
        if len(passes) > 15:
            say(f"  {sum(list(passes.values())[15:]):8.3f}         {len(passes) - 15} smaller ones")
        say(f"  {whole:8.3f}         together; timing them cost {ms(cost)} of it")
    else:
        say("  Its passes were not timed (the log's level \"passes\" does).")

    say("\nProcessor, ms a frame. The threads work beside each other, each has the whole frame:")
    for thread in ("host", "render"):
        work = log.frame_mean("Thread", "workMs", thread=thread)
        if work is None:
            continue
        say(f"  {thread} thread: {ms(log.frame_mean('Thread', 'frameMs', thread=thread))} = {ms(work)} work, "
            f"{ms(log.frame_mean('Thread', 'knownWaitsMs', thread=thread))} known waits, "
            f"{ms(log.frame_mean('Thread', 'idleMs', thread=thread))} nothing to do; it ran "
            f"{ms(log.frame_mean('Thread', 'ranMs', thread=thread))}")
        for path, value in tree(log.parts(thread)):
            say(f"  {value:8.2f}  {'  ' * depth(path)}{path.rsplit(' > ', 1)[-1]}")
    say(f"  all other threads ran {ms(log.frame_mean('Thread', 'ranMs', thread='all others'))}")

    lost, slow = sum(r.one("Frames").number("slowLostMs") or 0 for r in log.reports), log.count("slow")
    say(f"\nSlow frames: {slow}, together {lost:.0f} ms longer than usual ({percent(lost / 1000 / log.seconds)} of the time)")
    for cause, (count, milliseconds) in log.causes().items():
        say(f"  {milliseconds:8.0f} ms in {count:4}: {cause}")
    longest = sorted(log.of("Slow"), key=lambda row: -(row.number("ms") or 0))[:5]
    if longest:
        say("  The longest:")
    for row in longest:
        say(f"  {ms(row.number('ms')):>8} ms, usually {ms(row.number('usualMs'))}: frame {row['frame']}, {row['cause']}" +
            (f" ({row['evidence']})" if row["evidence"] else ""))

    used, allowed = log.highest("cardUsedMiB"), log.highest("cardAllowedMiB")
    mib = lambda value: "n/a" if value is None else f"{value:.0f} MiB"
    say(f"\nMemory: at most {mib(used)} of the card's {mib(allowed)} allowed, the program {mib(log.highest('processMiB'))}")
    for row in log.of("MemoryGrowth"):
        say(f"  grew by {row['grewMiB']} MiB in {row['inSeconds']} s, {row['ourAllocationsMiB']} MiB of it taken by OpenRemix")
    for unit in ("instances", "draws"):
        value = log.frame_mean("Scene", unit)
        if value is not None:
            say(f"Scene: {value:.0f} {unit}, lights {ms(log.frame_mean('Scene', 'activeLights'))}, "
                f"{ms(log.frame_mean('Scene', 'litPixelsPercent'))} % of the pixels lit")
    counts = log.table("Count", lambda row: row["name"], "perFrame")
    for name, value in list(counts.items())[:12]:
        say(f"  {value:10.2f} a frame: {name}")
    return "\n".join(out + troubles(log))


def troubles(log):
    """What a reader of the figures has to know beside them."""
    out = []
    inactive = log.last("NotInEffect")["settings"]
    if inactive and inactive != "nothing":
        out.append(f"Asked for and not in effect: {inactive}.")
    stops = [row for row in log.rows if row.tag in ("Stop", "GpuStall")]
    if stops:
        out.append(f"No picture came for a while: {stops[0].text} ({len(stops)} rows [{stops[0].tag}] in the log).")
    lost = sum(row.number("eventsLost") or 0 for row in (report.head for report in log.reports))
    if lost:
        out.append(f"{lost:.0f} events found no room in the log's queue: some frames are missing from the figures.")
    return [""] + out if out else []


def explain(log):
    out = []
    say = out.append
    f = figures(log.times)
    rendered, generated = log.count("rendered"), log.count("generated")
    say(f"In {duration(log.seconds)} the program ran at {rendered / log.seconds:.0f} frames a second: usually "
        f"{f['median']:.1f} ms for a frame, the slowest 1 % took {f['slowest 1 %']:.1f} ms, the longest {f['longest']:.0f} ms.")
    if generated:
        say(f"With the generated pictures between them, {(rendered + generated) / log.seconds:.0f} a second were shown.")

    limits = log.limits()
    main, share = next(iter(limits.items()))
    others = ", ".join(f"{by} ({percent(s)})" for by, s in list(limits.items())[1:4] if s >= .05)
    often = "all the time" if share > .95 else f"{percent(share)} of the time"
    busy = log.frame_mean("Limit", "cardHadWorkPercent")
    processor = log.frame_mean("Limit", "busierThreadMs")
    if main == "n/a":
        say("What limits it is not known: neither the card's times nor the processor's were measured.")
    else:
        say(f"What limits it is {main}, {often}." + (f" At other times: {others}." if others else ""))
    passes, whole = log.passes(), 0
    if main.startswith(CARD):
        if processor:
            say(f"Without the card, the processor's side would allow about {1000 / max(processor, .01):.0f} frames a second.")
        if "V-Sync" in main:
            say("V-Sync is on, so the card may only be waiting for the screen. Switch it off to measure.")
        if passes:
            whole = sum(passes.values())
            top = list(passes.items())[:3]
            say("Most of the card's time is " +
                ", ".join(f"{name} ({value:.1f} ms, {percent(value / max(whole, 1e-9))})" for name, value in top) +
                f", out of {whole:.1f} ms a frame.")
        else:
            say("For the card's passes, record a log with the level \"passes\".")
    elif main != "n/a":
        if busy is not None:
            say(f"The card had work only {busy:.0f} % of the time: a lower resolution would not make it much faster.")
        if "waiting by itself" in main:
            say("The thread that calls Present hardly ran: look for a frame limit, or at what the host's other threads do.")
        thread = "render" if "render thread" in main else "host"
        # Leaves only: what has parts of its own would be named twice.
        parts = log.parts(thread)
        leaves = [(path, value) for path, value in parts.items()
                  if not any(other.startswith(path + " > ") for other in parts) and not path.startswith("waiting for")]
        if leaves:
            say(f"The {thread} thread's largest parts: " +
                ", ".join(f"{path} ({value:.1f} ms)" for path, value in leaves[:3]) + ".")
        if main == "the host's own work" and not any(path.startswith("the host itself > ") for path in parts):
            say("The host does not name its parts (remixapi_BeginPerformancePartEXT), so what it does is not known.")

    lost = sum(r.one("Frames").number("slowLostMs") or 0 for r in log.reports) / 1000 / log.seconds
    slow = log.count("slow")
    if slow:
        say(f"{slow} frames ({100 * slow / max(rendered, 1):.1f} %) were clearly slower than those before them. "
            f"They cost {100 * lost:.1f} % of the time" + (", and are felt as stutter." if f["longest"] > 50 else "."))
        causes = list(log.causes().items())[:3]
        if causes:
            say("Mostly because of: " + "; ".join(f"{cause} ({count} times, {lost_:.0f} ms)"
                                                  for cause, (count, lost_) in causes) + ".")
    else:
        say("No frame was clearly slower than those before it.")

    used, allowed = log.highest("cardUsedMiB"), log.highest("cardAllowedMiB")
    if used and allowed and used > .9 * allowed:
        say(f"The card's memory is nearly full ({used:.0f} of {allowed:.0f} MiB allowed): the driver may move things out, "
            "which shows as slow frames.")
    if log.seconds < 20:
        say("The log is short: another run may give other figures.")
    return "\n".join(out + troubles(log))


# What is between two blocks of frames by chance alone. Student's t, 95 %, by degrees of freedom.
T = {1: 12.7, 2: 4.3, 3: 3.18, 4: 2.78, 5: 2.57, 6: 2.45, 7: 2.36, 8: 2.31, 9: 2.26}


def verdict(before, after, strict=1.):
    """(difference, what it is worth) of two lists of blocks' values."""
    difference = mean(after) - mean(before)
    if min(len(before), len(after)) < 3:
        return difference, "too short to say"
    spread = lambda v: sum((x - mean(v)) ** 2 for x in v) / (len(v) - 1) / len(v)
    noise = T.get(min(len(before), len(after)) - 1, 2.2) * math.sqrt(spread(before) + spread(after)) * strict
    if abs(difference) <= max(noise, .005 * abs(mean(before))):
        return difference, "within the noise"
    return difference, "less" if difference < 0 else "MORE"


def blocks(times, seconds=5):
    """Frames lie in stretches that are alike: whole stretches are compared, not frames."""
    out, block, sum_ = [], [], 0
    for time in times:
        block.append(time)
        sum_ += time
        if sum_ >= 1000 * seconds:
            out.append(block)
            block, sum_ = [], 0
    return out or [block]


def differences(before, after):
    """(why the two cannot be compared, what else differs)"""
    hard, soft = [], []
    a, b = before.last("Picture"), after.last("Picture")
    def differ(where, what, x, y):
        if x != y:
            where.append(f"{what}: {x or 'n/a'} against {y or 'n/a'}")
    differ(hard, "card", before.last("Device")["card"], after.last("Device")["card"])
    for key, what in (("renderer", "renderer"), ("rendered", "rendered resolution"), ("shown", "shown resolution"),
                      ("upscaler", "upscaler"), ("quality", "upscaler quality"), ("vsync", "V-Sync"),
                      ("generatedPerFrame", "generated pictures")):
        differ(hard, what, a[key], b[key])
    for log in (before, after):
        pictures = list(dict.fromkeys(picture_text(row) for row in log.of("Picture")))
        if len(pictures) > 1:
            hard.append(f"{log.name} changed in the middle: " + " / ".join(pictures))
    for unit in ("instances", "draws"):
        x, y = before.frame_mean("Scene", unit), after.frame_mean("Scene", unit)
        if x and y and abs(x - y) > .05 * max(x, y):
            (hard if abs(x - y) > .25 * max(x, y) else soft).append(f"scene size: {x:.0f} against {y:.0f} {unit}")
    differ(soft, "driver", before.last("Device")["driver"], after.last("Device")["driver"])
    differ(soft, "OpenRemix", before.head["openremix"], after.head["openremix"])
    differ(soft, "level of the log", before.reports[-1].head["level"], after.reports[-1].head["level"])
    x, y = before.settings(), after.settings()
    for name in sorted(x.keys() | y.keys()):
        if name != "rtx.native.performanceLog":
            differ(soft, name, x.get(name, "its default"), y.get(name, "its default"))
    return hard, soft


def together(tables, least):
    """A part near the log's border is a row in one report and among the smaller
    parts in the next: there, then, in all of them."""
    everywhere = [name for name in tables[0][0] if all(name in report for table in tables for report in table)]
    def place(name, value):
        if name not in everywhere and value < least:
            above = name.rsplit(" > ", 1)[0] + " > " if depth(name) else ""
            if not above or above[:-3] in everywhere:
                return above + "smaller parts"
            return None  # in a part that is among them itself
        return name
    out = []
    for table in tables:
        out.append([])
        for report in table:
            sums = defaultdict(float)
            for name, value in report.items():
                to = place(name, value)
                if to:
                    sums[to] += value
            out[-1].append(dict(sums))
    return out


def compare(before, after, anyway=False):
    hard, soft = differences(before, after)
    out = [f"before: {before.name}, {duration(before.seconds)}    after: {after.name}, {duration(after.seconds)}"]
    if hard:
        out += ["", "NOT COMPARABLE, the two did different work:"] + [f"  {text}" for text in hard]
        if not anyway:
            raise LogError("\n".join(out + ["(--anyway compares them all the same)"]))
    if soft:
        out += ["", "WARNING, this differs as well:"] + [f"  {text}" for text in soft]
    line = "{:<52}{:>9}{:>9}{:>9}{:>8}  {}"
    out += ["", line.format("ms a frame", "before", "after", "change", "", "")]

    def row(name, x, y, strict=1., always=True):
        difference, worth = verdict(x, y, strict)
        if always or worth in ("less", "MORE"):
            share = f"{100 * difference / mean(x):+.1f} %" if mean(x) else "new"
            out.append(line.format(name if len(name) < 52 else "..." + name[-48:], f"{mean(x):.2f}", f"{mean(y):.2f}",
                                   f"{difference:+.2f}", share, worth))
        return worth in ("less", "MORE")
    sides = [blocks(log.times) for log in (before, after)]
    for name in ("mean", "median", "slowest 5 %", "slowest 1 %"):
        row("frame time, " + name, *[[figures(block)[name] for block in side] for side in sides])

    def values(log, tag, key, **match):
        found = [report.one(tag, **match).number(key) for report in log.reports]
        return [value for value in found if value is not None]
    for name, tag, key, match in (("the card with work", "Card", "ms", {"time": "had work"}),
                                  ("host thread, work", "Thread", "workMs", {"thread": "host"}),
                                  ("render thread, work", "Thread", "workMs", {"thread": "render"}),
                                  ("all other threads, processor time", "Thread", "ranMs", {"thread": "all others"})):
        x, y = values(before, tag, key, **match), values(after, tag, key, **match)
        if x and y:
            row(name, x, y)

    # Many rows: some are over the border by chance, so it is higher for them.
    def many(title, tag, key, **match):
        tables = []
        for log in (before, after):
            reports = [report for report in log.reports if report.of(tag)]
            tables.append([{r[key]: r.number("ms") or 0 for r in report.of(tag)
                            if all(r[k] == v for k, v in match.items())} for report in reports])
        if tag == "Part" and all(tables):
            tables = together(tables, .03 * mean(before.times))
        names = list(dict.fromkeys(name for table in tables for report in table for name in report))
        if not names or not all(tables):
            return
        out.append(title)
        rows = [(name, [report.get(name, 0) for report in tables[0]], [report.get(name, 0) for report in tables[1]])
                for name in names]
        rows.sort(key=lambda r: -abs(mean(r[2]) - mean(r[1])))
        quiet = sum(not row("  " + name, x, y, 1.5, False) for name, x, y in rows)
        out.append(f"  {quiet} rows within the noise, or too short to say")
    many("the card's passes:", "Pass", "name")
    many("the host thread's parts:", "Part", "path", thread="host")
    many("the render thread's parts:", "Part", "path", thread="render")

    for name, log in (("before", before), ("after", after)):
        by, share = next(iter(log.limits().items()))
        out.append(f"{name}: limited by {by} ({percent(share)}), {log.count('slow')} slow frames, at most "
                   f"{log.highest('cardUsedMiB') or 0:.0f} MiB on the card")
    out.append("The noise is the one inside each run. Two runs of the same build tell how far runs differ by themselves.")
    return "\n".join(out)


PAGE = """<!DOCTYPE html><html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width">
<title>@TITLE@</title><style>
:root{color-scheme:light dark;--page:#f9f9f7;--card:#fcfcfb;--ink:#0b0b0b;--soft:#52514e;--grid:#e1e0d9;--mark:#2a78d6}
@media(prefers-color-scheme:dark){:root{--page:#0d0d0d;--card:#1a1a19;--ink:#fff;--soft:#c3c2b7;--grid:#2c2c2a;--mark:#3987e5}}
body{font:15px/1.5 system-ui,sans-serif;background:var(--page);color:var(--ink);max-width:1100px;margin:2em auto;padding:0 1em}
section{background:var(--card);border:1px solid var(--grid);border-radius:8px;padding:1em;margin:1em 0}
h1,h2{font-weight:600;margin:0 0 .4em;font-size:1.4em}h2{font-size:1.05em}p{margin:.3em 0;color:var(--soft)}
canvas{width:100%;height:280px;display:block}#tip{min-height:1.5em;font-variant-numeric:tabular-nums}
pre{overflow:auto;font-size:13px;margin:0}.bar{display:grid;grid-template-columns:minmax(0,24em) 5em 1fr;gap:.6em;align-items:center}
.bar i{display:block;height:12px;border-radius:0 4px 4px 0;background:var(--mark)}.bar b{font-weight:400;text-align:right}
</style><h1>@TITLE@</h1><section>@WORDS@</section>
<section><h2>Frame times, ms</h2><p>Each column of the picture shows the shortest to the longest frame of its stretch.
A triangle: longer than the scale.</p><canvas id="c"></canvas><p id="tip">Point at the curve for its values.</p></section>
@BARS@<section><h2>All figures</h2><pre>@FIGURES@</pre></section><script>{
const t=@TIMES@,starts=[];let sum=0;for(const v of t){starts.push(sum);sum+=v}
const c=document.getElementById('c'),tip=document.getElementById('tip'),g=c.getContext('2d'),L=44,B=22;let cols=[];
const sorted=[...t].sort((a,b)=>a-b),top=Math.min(sorted.at(-1),4*sorted[sorted.length>>1])*1.05;
const time=ms=>{const s=ms/1000;return s<120?s.toFixed(1)+' s':Math.floor(s/60)+' min '+Math.floor(s%60)+' s'};
function draw(at=-1){const r=devicePixelRatio||1,w=c.clientWidth,h=c.clientHeight,css=n=>getComputedStyle(document.documentElement).getPropertyValue(n);
c.width=w*r;c.height=h*r;g.scale(r,r);const W=w-L,H=h-B,y=v=>H-Math.min(v,top)/top*(H-8);cols=Array.from({length:W},()=>null);
t.forEach((v,i)=>{const x=Math.min(W-1,Math.floor(starts[i]/sum*W)),o=cols[x]??={lo:v,hi:v,first:i,last:i};o.lo=Math.min(o.lo,v);o.hi=Math.max(o.hi,v);o.last=i});
g.font='12px system-ui';g.strokeStyle=css('--grid');g.fillStyle=css('--soft');g.lineWidth=1;
const step=[.5,1,2,5,10,20,50,100,200,500,1000,5000].find(s=>top/s<=6)||1e4;
for(let v=0;v<=top;v+=step){g.beginPath();g.moveTo(L,y(v));g.lineTo(w,y(v));g.stroke();g.textAlign='right';g.fillText(v,L-6,y(v)+4)}
g.textAlign='left';g.fillText('0',L,h-5);g.textAlign='right';g.fillText(time(sum),w,h-5);
g.strokeStyle=g.fillStyle=css('--mark');g.lineWidth=2;g.beginPath();let before=null;
cols.forEach((o,x)=>{if(!o)return;if(before!==null)g.lineTo(L+x,y((o.lo+o.hi)/2));g.moveTo(L+x,y(o.lo)+.5);g.lineTo(L+x,y(o.hi)-.5);before=x});g.stroke();
cols.forEach((o,x)=>{if(o&&o.hi>top){g.beginPath();g.moveTo(L+x-5,8);g.lineTo(L+x+5,8);g.lineTo(L+x,0);g.fill()}});
if(at>=0){g.strokeStyle=css('--soft');g.lineWidth=1;g.beginPath();g.moveTo(L+at,0);g.lineTo(L+at,H);g.stroke()}}
c.onpointermove=e=>{let x=Math.floor(e.clientX-c.getBoundingClientRect().left-L);if(x<0)return;while(x>0&&!cols[x])--x;const o=cols[x];if(!o)return;
draw(x);tip.textContent=time(starts[o.first])+': '+(o.first==o.last?t[o.first].toFixed(2)+' ms':(o.last-o.first+1)+' frames, '+o.lo.toFixed(2)+' to '+o.hi.toFixed(2)+' ms')};
c.onpointerleave=()=>{draw();tip.textContent='Point at the curve for its values.'};onresize=()=>draw();
matchMedia('(prefers-color-scheme:dark)').onchange=()=>draw();draw()}</script></html>
"""


def page(log):
    def bars(title, table, most=12):
        rows = list(table.items())[:most]
        if not rows:
            return ""
        largest = max(value for _, value in rows) or 1
        return f"<section><h2>{html.escape(title)}</h2>" + "".join(
            f'<div class="bar"><span>{html.escape(name)}</span><b>{value:.2f}</b>'
            f'<i style="width:{100 * max(value, 0) / largest:.1f}%"></i></div>' for name, value in rows) + "</section>"
    top = lambda thread: {path: value for path, value in log.parts(thread).items() if not depth(path)}
    content = {"TITLE": html.escape(log.name), "WORDS": "".join(f"<p>{html.escape(line)}</p>" for line in
                                                                explain(log).splitlines() if line),
               "BARS": bars("The card's passes, ms a frame", log.passes()) +
                       bars("The host's thread, ms a frame", top("host")) +
                       bars("The render thread, ms a frame", top("render")) +
                       bars("Slow frames by cause, ms lost", {c: v[1] for c, v in log.causes().items()}),
               "FIGURES": html.escape(summary(log)), "TIMES": json.dumps(log.times, separators=(",", ":"))}
    return re.sub("@([A-Z]+)@", lambda match: content[match.group(1)], PAGE)


def main(arguments=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    for name, files in (("explain", ["log"]), ("summary", ["log"]), ("compare", ["before", "after"]),
                        ("html", ["log"])):
        command = commands.add_parser(name)
        for file in files:
            command.add_argument(file)
        command.add_argument("--section", help="only what the host marked with this name")
        command.add_argument("--skip", type=float, default=0, metavar="SECONDS", help="leave out the start")
        if name == "compare":
            command.add_argument("--anyway", action="store_true", help="also when the two did different work")
        if name == "html":
            command.add_argument("page", nargs="?", help="the page to write; else beside the log")
    options = parser.parse_args(arguments)
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")  # names can have any letter
    try:
        if options.command == "compare":
            logs = [read(path, options.section, options.skip) for path in (options.before, options.after)]
            print(compare(*logs, options.anyway))
            return 0
        log = read(options.log, options.section, options.skip)
        if options.command == "html":
            target = Path(options.page) if options.page else Path(options.log).with_suffix(".html")
            target.write_text(page(log), encoding="utf-8")
            print(f"Written: {target}")
        else:
            print(explain(log) if options.command == "explain" else summary(log))
        return 0
    except LogError as error:
        print(error, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
