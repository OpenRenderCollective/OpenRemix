"""The reader of the performance log, with small made-up logs."""
import contextlib
import io
import random
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts" / "common"))
from performance_log import Log, LogError, compare, explain, figures, main, page, summary, verdict


def log(frame=10., reports=6, seed=1, limit="the card", trace=6., card="Card A", rendered="1280x720", instances=5000,
        slow=0, settings=(), sections=(), name="made up", ending=True, start=10 * 3600):
    """Reports of 5 s, each with its times around `frame`."""
    random_, lines, now = random.Random(seed), ["# a comment"], start

    def row(text):
        ms = round(now * 1000)
        lines.append(f"[{ms // 3600000 % 24:02}:{ms // 60000 % 60:02}:{ms // 1000 % 60:02}.{ms % 1000:03}] {text}")
    row("[Log] format=1 openremix=1.2 date=2030-01-02 level=passes")
    row(f'[Device] card="{card}" driver="driver 1" unheardOf=yes')
    row("[System] processorThreads=8")
    for key, value in settings:
        row(f'[Setting] name={key} value="{value}"')
    row('[Unheard] of="a tag of a later version"')
    for number in range(reports):
        times, lost = [], 0
        while sum(times) < 5000:
            times.append(random_.gauss(frame, .02 * frame))
        for i in range(slow):
            times[40 * (i + 1)] += 90
            lost += 90
            row(f'[Slow] frame={i} ms=100.00 usualMs={frame:.2f} cardMs=n/a cause="the host itself > \\"old\\" town"')
        now += sum(times) / 1000
        n, jitter = len(times), random_.gauss(1, .01)
        section = f' section="{sections[number]}"' if number < len(sections) else ""
        row(f"[Report] number={number + 1} level=passes seconds={sum(times) / 1000:.2f} frames=0-{n}{section}")
        row(f"[Frames] rendered={n} fps={1000 / frame:.2f} slow={slow} slowLostMs={lost} generated={n} "
            "repeatedWhilePreparing=0")
        row(f'[Limit] by="{limit}" cardHadWorkPercent={96 if limit == "the card" else 40} cardIdleMs=0.40 '
            f"busierThreadMs=5.00 frameMs={frame}")
        row(f'[Card] time="had work" frames={n} ms={trace * jitter + 2:.2f}')
        row(f"[Thread] thread=host frameMs={frame} workMs={5 * jitter:.2f} knownWaitsMs={frame - 5:.2f} idleMs=0.00 ranMs=n/a")
        row(f'[Part] thread=host path="the host itself" ms={5 * jitter:.2f}')
        row(f'[Part] thread=host path="the host itself > ai" ms={3 * jitter:.2f}')
        row(f'[Part] thread=host path="waiting for the render thread" ms={frame - 5:.2f}')
        # Near the border: a row of its own in every other report.
        row(f'[Part] thread=host path="{"mods in Present" if number % 2 else "smaller parts"}" ms=0.20')
        if slow:
            row(f'[Cause] cause="the host itself > \\"old\\" town" frames={slow} lostMs={lost}')
        row(f"[Passes] timedFrames={n // 2} ms={trace + 2} timersCostMs=0.020")
        row(f'[Pass] name="Trace (direct)" ms={trace * jitter:.3f}')
        row(f'[Pass] name="Tone mapping" ms={2 * jitter:.3f}')
        row(f'[Picture] renderer="ray traced" rendered={rendered} shown=2560x1440 upscaler=DLSS quality=quality '
            "generatedPerFrame=1 vsync=no lowLatency=no")
        row(f"[Scene] instances={instances} activeLights=12 litPixelsPercent=100.0")
        row("[Memory] cardUsedMiB=3000 cardAllowedMiB=8000 cardHighestMiB=3100 processMiB=n/a")
        for i in range(0, n, 100):
            row(f'[Times] first={i} ms="{" ".join(f"{time:.2f}" for time in times[i:i + 100])}"')
    row("[End] seconds=1" if ending else "[Now] seconds=2.0 rendered=1")
    return "\n".join(lines) + "\n"


class Reading(unittest.TestCase):
    def test_every_frame_counts(self):
        f = figures([10.] * 98 + [40., 400.])
        self.assertEqual((f["median"], f["longest"], f["slowest 1 %"]), (10, 400, 400))
        self.assertAlmostEqual(f["mean"], 14.2)
        self.assertAlmostEqual(f["slowest 5 %"], 94)

    def test_rows(self):
        read = Log(log(slow=2, settings=[("rtx.a", "two words")]))
        self.assertEqual(len(read.reports), 6)
        self.assertEqual(read.settings(), {"rtx.a": "two words"})
        self.assertEqual(read.causes(), {'the host itself > "old" town': [12, 1080]})
        self.assertIsNone(read.highest("processMiB"))  # n/a is not 0
        self.assertEqual(read.count("rendered"), len(read.times))

    def test_what_is_no_log(self):
        for text in ("", "anything", "[10:00:00.000] [Perf] an older one"):
            with self.assertRaises(LogError):
                Log(text)
        with self.assertRaisesRegex(LogError, "format 2"):
            Log(log().replace("format=1", "format=2"))
        with self.assertRaisesRegex(LogError, "ended too early"):
            Log(log(reports=0))

    def test_cut_off_and_past_midnight(self):
        text = log(start=24 * 3600 - 8)
        read = Log(text)
        self.assertEqual(len(read.reports), 6)
        self.assertGreater(read.reports[-1].head.seconds, 86400)
        self.assertGreaterEqual(len(Log(text[:len(text) // 2]).reports), 2)  # the program was ended
        self.assertIn("no end", summary(Log(log(ending=False))))

    def test_sections_and_start(self):
        text = log(sections=["menu", "town", "town", "menu", "menu", "menu"])
        self.assertEqual(len(Log(text, section="town").reports), 2)
        self.assertEqual(len(Log(text, skip=12).reports), 3)
        with self.assertRaisesRegex(LogError, "it has menu, town"):
            Log(text, section="castle")

    def test_a_change_counts_from_where_it_stands(self):
        text = log(reports=2, settings=[("rtx.a", "1")])
        change = '[10:00:11.000] [Setting] name=rtx.a value=2 was=1\n'
        self.assertEqual(Log(text + change).settings(), {"rtx.a": "1"})


class Words(unittest.TestCase):
    def test_the_card(self):
        words = explain(Log(log(slow=1)))
        self.assertIn("What limits it is the card, all the time.", words)
        self.assertIn("Trace (direct) (6.0 ms, 75 %)", words)
        self.assertIn('the host itself > "old" town (6 times, 540 ms)', words)
        self.assertIn("200 frames a second", words)  # what the processor would allow

    def test_the_host(self):
        words = explain(Log(log(limit="the host's own work")))
        self.assertIn("The card had work only 40 % of the time", words)
        self.assertIn("the host itself > ai (3.0 ms)", words)
        self.assertNotIn("waiting for the render thread", words)
        self.assertIn("No frame was clearly slower", words)

    def test_summary(self):
        text = summary(Log(log(slow=1)))
        for part in ("longest          100", "Trace (direct)", "    ai", "Slow frames: 6", "3000 MiB of the card's 8000 MiB", "n/a",
                     "shown with"):
            self.assertIn(part, text)

    def test_page(self):
        text = page(Log(log(card="<b>&"), name="a<b"))
        self.assertIn("<title>a&lt;b</title>", text)
        self.assertNotIn("<b>&,", text)
        self.assertNotRegex(text, "@[A-Z]+@|src=|https?:")  # nothing from elsewhere


class Comparing(unittest.TestCase):
    def line(self, text, name):
        return next(line for line in text.splitlines() if line.strip().startswith(name))

    def test_noise_and_change(self):
        same = compare(Log(log(seed=1)), Log(log(seed=2)))
        self.assertIn("within the noise", self.line(same, "frame time, mean"))
        self.assertNotIn("MORE", same)
        faster = compare(Log(log(seed=1)), Log(log(seed=2, frame=9, trace=5)))
        self.assertTrue(self.line(faster, "frame time, mean").endswith("less"))
        self.assertTrue(self.line(faster, "Trace (direct)").endswith("less"))
        self.assertNotIn("Tone mapping", faster)
        self.assertNotIn("mods in Present", faster)  # one of the smaller parts in every report
        slower = compare(Log(log(seed=2, frame=9)), Log(log(seed=1)))
        self.assertTrue(self.line(slower, "frame time, mean").endswith("MORE"))
        self.assertIn("too short to say", compare(Log(log(reports=1)), Log(log(reports=1, frame=8))))
        self.assertEqual(verdict([1, 1, 1], [1, 1, 1])[1], "within the noise")

    def test_other_work_is_refused(self):
        for other in ({"card": "Card B"}, {"rendered": "1920x1080"}, {"instances": 9000}):
            with self.assertRaisesRegex(LogError, "NOT COMPARABLE"):
                compare(Log(log()), Log(log(**other)))
            self.assertIn("NOT COMPARABLE", compare(Log(log()), Log(log(**other)), anyway=True))

    def test_other_settings_are_said(self):
        text = compare(Log(log(settings=[("rtx.a", "1")])), Log(log(instances=5400, settings=[("rtx.b", "2")])))
        self.assertIn("WARNING", text)
        for part in ("rtx.a: 1 against its default", "rtx.b: its default against 2", "5000 against 5400 instances"):
            self.assertIn(part, text)


class Commands(unittest.TestCase):
    def test_each(self):
        with tempfile.TemporaryDirectory() as directory:
            a, b, c = (Path(directory) / name for name in ("a.log", "b.log", "c.log"))
            a.write_text(log(), encoding="utf-8")
            b.write_text(log(seed=2), encoding="utf-8")
            c.write_text(log(card="Card B"), encoding="utf-8")
            out = io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
                self.assertEqual(main(["summary", str(a)]), 0)
                self.assertEqual(main(["explain", str(a), "--skip", "6"]), 0)
                self.assertEqual(main(["compare", str(a), str(b)]), 0)
                self.assertEqual(main(["compare", str(a), str(c)]), 1)
                self.assertEqual(main(["compare", str(a), str(c), "--anyway"]), 0)
                self.assertEqual(main(["html", str(a)]), 0)
                self.assertEqual(main(["summary", str(Path(directory) / "none.log")]), 1)
            self.assertTrue((Path(directory) / "a.html").exists())
            self.assertIn("cannot be read", out.getvalue())


if __name__ == "__main__":
    unittest.main()
