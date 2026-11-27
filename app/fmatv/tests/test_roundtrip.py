#!/usr/bin/env python3
"""Real codec + FM waveform tests; no radio or RF transmission."""
import array
import json
import math
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import unittest

BINARY = str(Path(sys.argv.pop(1)).resolve()) if len(sys.argv) > 1 else str(
    Path(__file__).resolve().parents[1] / "build" / "fmatv"
)


def run(*args, **kwargs):
    return subprocess.run(
        args, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        timeout=60, **kwargs
    )


def probe(path):
    return json.loads(run(
        "ffprobe", "-v", "error", "-show_streams", "-of", "json", str(path)
    ).stdout)["streams"]


def tone_fraction(samples, frequency=1000):
    re = sum(v * math.cos(2 * math.pi * frequency * k / 48000)
             for k, v in enumerate(samples))
    im = sum(v * math.sin(2 * math.pi * frequency * k / 48000)
             for k, v in enumerate(samples))
    power = sum(v * v for v in samples)
    return 2 * (re * re + im * im) / (len(samples) * power), math.sqrt(power / len(samples))


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class RoundTrip(unittest.TestCase):
    def source(self, directory, standard, codec="mpeg2video", audio=True):
        path = directory / "source.ts"
        rate = "25" if standard == "pal" else "30000/1001"
        args = ["ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                f"smptebars=size=320x240:rate={rate}"]
        if audio:
            # Loud enough to catch audio-demodulation aliasing at 48 kHz;
            # stereo 44.1 kHz also exercises downmixing and resampling.
            args += ["-f", "lavfi", "-i", "sine=frequency=1000:sample_rate=44100",
                     "-af", "volume=5", "-ac", "2"]
        args += ["-t", "0.64", "-c:v", codec, "-bf", "0"]
        if codec == "libx264":
            args += ["-preset", "ultrafast", "-tune", "zerolatency"]
        if audio:
            args += ["-c:a", "aac" if codec == "libx264" else "mp2"]
        args += ["-f", "mpegts", str(path)]
        run(*args)
        return path

    def check_output(self, output, source, fps):
        streams = probe(output)
        self.assertEqual([s["codec_name"] for s in streams], ["mpeg2video", "mp2"])
        video, audio = streams
        self.assertEqual(video["r_frame_rate"], fps)
        self.assertEqual((video["width"], video["height"]), (320, 240))
        self.assertEqual((audio["sample_rate"], audio["channels"]), ("48000", 1))
        self.assertLess(abs(float(video["start_time"]) - float(audio["start_time"])), 0.05)
        self.assertLess(abs(float(video["duration"]) - float(audio["duration"])), 0.05)
        decoded = run("ffmpeg", "-v", "error", "-i", str(output),
                      "-map", "0:v:0", "-pix_fmt", "rgb24", "-f", "rawvideo", "-").stdout
        original = run("ffmpeg", "-v", "error", "-i", str(source),
                       "-map", "0:v:0", "-pix_fmt", "rgb24", "-f", "rawvideo", "-").stdout
        frame_bytes = 320 * 240 * 3
        self.assertGreaterEqual(len(decoded), frame_bytes * 12)
        got, expected = decoded[-frame_bytes:], original[-frame_bytes:]
        # Ignore bar transitions and the vertical acquisition interval.
        indices = [3 * (y * 320 + x) + q
                   for y in range(40, 150, 10)
                   for x in range(20, 310, 40) for q in range(3)]
        error = sum(abs(got[i] - expected[i]) for i in indices) / len(indices)
        self.assertLess(error, 30, f"video color mean error: {error:.2f}")
        pcm = array.array("h", run(
            "ffmpeg", "-v", "error", "-i", str(output), "-map", "0:a:0",
            "-ac", "1", "-ar", "48000", "-f", "s16le", "-"
        ).stdout)
        if sys.byteorder != "little":
            pcm.byteswap()
        fraction, rms = tone_fraction(pcm[4800:19200])
        self.assertGreater(fraction, 0.75, f"audio tone power fraction: {fraction:.3f}")
        self.assertGreater(rms, 2000)

    def test_pal_ntsc_compressed_roundtrip(self):
        for standard, codec, polarity, subcarrier, emphasis in [
            ("ntsc", "mpeg2video", "1", "4.5e6", "0"),
            ("pal", "libx264", "-1", "6.5e6", "50"),
        ]:
            with self.subTest(standard=standard), tempfile.TemporaryDirectory() as temp:
                d = Path(temp)
                source = self.source(d, standard, codec)
                iq, output = d / "rf.iq", d / "received.ts"
                common = ["--std", standard, "--polarity", polarity, "--asub", subcarrier,
                          "--emphasis", emphasis, "--iq", str(iq)]
                run(BINARY, "tx", "--input", str(source), *common)
                self.assertGreater(iq.stat().st_size, 50_000_000)
                run(BINARY, "rx", "--output", str(output), *common)
                self.check_output(output, source, "25/1" if standard == "pal" else "30000/1001")

    def test_video_only_and_subcarrier_off(self):
        with tempfile.TemporaryDirectory() as temp:
            d = Path(temp)
            source = self.source(d, "ntsc", audio=False)
            iq, output = d / "rf.iq", d / "received.ts"
            result = run(BINARY, "tx", "--input", str(source), "--asub", "0", "--iq", str(iq))
            self.assertIn(b"input has no audio", result.stderr)
            run(BINARY, "rx", "--asub", "0", "--iq", str(iq), "--output", str(output))
            pcm = array.array("h", run(
                "ffmpeg", "-v", "error", "-i", str(output), "-map", "0:a:0",
                "-f", "s16le", "-"
            ).stdout)
            self.assertTrue(pcm)
            self.assertEqual(max(abs(v) for v in pcm), 0)

    def test_udp_input_and_output(self):
        with tempfile.TemporaryDirectory() as temp:
            d = Path(temp)
            source = self.source(d, "ntsc")
            iq, output = d / "rf.iq", d / "udp.ts"
            incoming, outgoing = free_port(), free_port()
            tx = subprocess.Popen(
                [BINARY, "tx", "--input", f"udp://127.0.0.1:{incoming}?fifo_size=100000",
                 "--frames", "12", "--iq", str(iq)],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE
            )
            sender = None
            try:
                time.sleep(0.3)
                sender = subprocess.Popen(
                    ["ffmpeg", "-v", "error", "-re", "-stream_loop", "-1", "-i", str(source),
                     "-c", "copy", "-f", "mpegts", f"udp://127.0.0.1:{incoming}?pkt_size=1316"],
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE
                )
                _, err = tx.communicate(timeout=20)
                self.assertEqual(tx.returncode, 0, err.decode())
            finally:
                if tx.poll() is None:
                    tx.kill()
                    tx.communicate()
                if sender is not None:
                    sender.terminate()
                    sender.communicate(timeout=5)
            # Capture datagrams directly so the test cannot hide a mux/protocol
            # failure behind ffmpeg remuxing the application's output.
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sink:
                sink.bind(("127.0.0.1", outgoing))
                sink.settimeout(0.1)
                rx = subprocess.Popen(
                    [BINARY, "rx", "--iq", str(iq), "--output",
                     f"udp://127.0.0.1:{outgoing}?pkt_size=1316"],
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE
                )
                try:
                    chunks = []
                    limit = time.monotonic() + 20
                    while time.monotonic() < limit:
                        try:
                            chunks.append(sink.recv(65536))
                        except socket.timeout:
                            if rx.poll() is not None:
                                break
                    _, err = rx.communicate(timeout=5)
                    self.assertEqual(rx.returncode, 0, err.decode())
                    output.write_bytes(b"".join(chunks))
                    self.assertEqual([s["codec_name"] for s in probe(output)], ["mpeg2video", "mp2"])
                finally:
                    if rx.poll() is None:
                        rx.kill()
                        rx.communicate()

    def test_invalid_input_and_shutdown(self):
        for args in [
            ["--rate", "nan"], ["--size", "999999x480"], ["--asub", "-1"],
            ["--dev", "0"], ["--polarity", "0"], ["--frames", "1.5"],
            ["--std", "secam"], ["--gain", "20"], ["--rate", "16e6"],
        ]:
            result = subprocess.run(
                [BINARY, "tx", *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=5
            )
            self.assertEqual(result.returncode, 2, args)
        with tempfile.TemporaryDirectory() as temp:
            d = Path(temp)
            bad = d / "invalid.ts"
            bad.write_bytes(b"not a transport stream")
            result = subprocess.run(
                [BINARY, "tx", "--input", str(bad), "--iq", str(d / "rf.iq")],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=15
            )
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse((d / "rf.iq").exists())
            truncated = d / "truncated.iq"
            truncated.write_bytes(b"\0" * 7)
            result = subprocess.run(
                [BINARY, "rx", "--iq", str(truncated), "--output", str(d / "out.ts")],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=5
            )
            self.assertNotEqual(result.returncode, 0)
            port = free_port()
            waiting = subprocess.Popen(
                [BINARY, "tx", "--input", f"udp://127.0.0.1:{port}", "--iq", str(d / "waiting.iq")],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE
            )
            time.sleep(0.3)
            waiting.terminate()
            waiting.communicate(timeout=5)
            self.assertFalse((d / "waiting.iq").exists())


if __name__ == "__main__":
    unittest.main()
