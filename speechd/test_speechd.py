#!/usr/bin/env python3
"""Exercise sd_reloq through Speech Dispatcher's module protocol.

No server is involved: the test speaks the module protocol on the module's
standard input and reads its replies, events and PCM. With --library, plain
speech is also compared sample for sample with the same text synthesized
directly through libreloq_eci.so, which shows that no markup, control text or
punctuation filtering reached the engine as speech. The module leaves out the
silence before the first sound, so the comparisons do as well.

Every setting is changed with the module's own --settings command while the
module runs, and must be heard in the next message exactly as the engine
renders it with the parameter that the NVDA add-on uses.
"""

import argparse
import ctypes
import os
from pathlib import Path
import select
import shutil
import statistics
import struct
import subprocess
import tempfile
import time

# The longest usual wait for a first sound or for silence, in seconds. A package
# that is built on a busy computer allows more: how fast the computer happens to
# be must not decide whether it can be installed.
SLOWEST = float(os.environ.get("RELOQ_SLOWEST", "0.05"))


class ModuleProcess:
    def __init__(self, binary, config, environment=None):
        self.process = subprocess.Popen(
            [binary, config], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, bufsize=0, env=environment)
        self.icons = []
        self.received = bytearray()
        self.searched = 0
        self.first_sound = self.first_samples = self.stop_time = None

    def send(self, data):
        self.process.stdin.write(data.encode("utf-8") if isinstance(data, str) else data)
        self.process.stdin.flush()

    def read_line(self, timeout=30):
        while (end := self.received.find(b"\n", self.searched)) < 0:
            self.searched = len(self.received)
            ready, _, _ = select.select([self.process.stdout], [], [], timeout)
            if not ready:
                raise AssertionError("module timed out")
            data = os.read(self.process.stdout.fileno(), 65536)
            if not data:
                error = self.process.stderr.read().decode("utf-8", "replace")
                raise AssertionError(f"module closed unexpectedly; stderr: {error}")
            self.received += data
        line = bytes(self.received[:end + 1])
        del self.received[:end + 1]
        self.searched = 0
        return line

    def expect(self, wanted):
        line = self.read_line()
        assert line == wanted, (wanted, line)

    def command_with_data(self, command, lines, acknowledgement):
        self.send(command + "\n")
        self.expect(acknowledgement)
        self.send("".join(f"{line}\n" for line in lines) + ".\n")

    def set(self, **values):
        self.command_with_data("SET", [f"{name}={value}" for name, value in values.items()],
                               b"203 OK RECEIVING SETTINGS\n")
        self.expect(b"203 OK SETTINGS RECEIVED\n")

    def list_voices(self):
        self.send("LIST VOICES\n")
        voices = []
        while True:
            line = self.read_line()
            if line == b"200 OK VOICE LIST SENT\n":
                return voices
            voices.append(line.decode("utf-8").removeprefix("200-").rstrip("\n").split("\t"))

    def speak(self, text, command="SPEAK", interrupt=None, at_once=False):
        self.icons = []
        self.first_sound = self.first_samples = self.stop_time = None
        self.command_with_data(command, [text], b"202 OK RECEIVING MESSAGE\n")
        sent = time.perf_counter()
        self.expect(b"200 OK SPEAKING\n")
        self.expect(b"701 BEGIN\n")
        audio = bytearray()
        marks = []
        metadata = {}
        interrupted = False
        if at_once:
            self.send(interrupt + "\n")
            interrupted = time.perf_counter()
        while True:
            line = self.read_line()
            if line.startswith(b"705-AUDIO\0"):
                if self.first_sound is None:
                    self.first_sound = time.perf_counter() - sent
                    self.first_samples = metadata["num_samples"]
                payload = line[len(b"705-AUDIO\0"):-1]
                at = 0
                while at < len(payload):
                    if payload[at] == 0x7D:
                        at += 1
                        audio.append(payload[at] ^ 0x20)
                    else:
                        audio.append(payload[at])
                    at += 1
                self.expect(b"705 AUDIO\n")
                if interrupt and not interrupted:
                    self.send(interrupt + "\n")
                    interrupted = time.perf_counter()
            elif line.startswith(b"705-"):
                key, value = line[4:].decode("ascii").strip().split("=", 1)
                metadata[key] = int(value)
            elif line.startswith(b"700-"):
                marks.append(line[4:].decode("utf-8").strip())
                self.expect(b"700 INDEX MARK\n")
            elif line.startswith(b"706-"):
                self.icons.append(line[4:].decode("utf-8").strip())
                self.expect(b"706 ICON\n")
            elif line in (b"702 END\n", b"703 STOP\n", b"704 PAUSE\n"):
                if interrupted:
                    self.stop_time = time.perf_counter() - interrupted
                return bytes(audio), metadata, marks, line.strip().decode("ascii")
            elif line.startswith(b"200 OK"):
                # The reply to an interrupting STOP or PAUSE.
                continue
            else:
                raise AssertionError(f"unexpected module response: {line!r}")

    def close(self):
        if self.process.poll() is None:
            self.send("QUIT\n")
            self.expect(b"210 OK QUIT\n")
        return self.process.wait(timeout=10)


def start(binary, config, environment=None):
    module = ModuleProcess(binary, config, environment)
    module.send("INIT\n")
    status = module.read_line()
    assert status.startswith(b"299-ReLoq C ") and status.endswith(b" initialized\n"), status
    module.expect(b"299 OK LOADED SUCCESSFULLY\n")
    module.command_with_data("AUDIO", ["audio_output_method=server"],
                             b"207 OK RECEIVING AUDIO SETTINGS\n")
    module.expect(b"203 OK AUDIO INITIALIZED\n")
    module.set(rate="0", pitch="0", pitch_range="0", volume="0", punctuation_mode="none",
               spelling_mode="off", cap_let_recogn="none", voice="male1",
               language="en-US", synthesis_voice="NULL")
    return module


def peak(audio):
    return max((abs(v) for v in struct.unpack(f"<{len(audio) // 2}h", audio)), default=0)


def without_first_silence(audio):
    at = 0
    while audio[at:at + 2] == b"\0\0":
        at += 2
    return audio[at:]


class Direct:
    """The same synthesis, through the public ECI library."""

    def __init__(self, library):
        h, i = ctypes.c_void_p, ctypes.c_int
        self.callback_type = ctypes.CFUNCTYPE(i, h, i, i, h)
        self.lib = ctypes.CDLL(str(Path(library).resolve()))
        for name, args, result in (
                ("eciNewEx", (i,), h), ("eciDelete", (h,), h),
                ("eciSetParam", (h, i, i), i),
                ("eciSetVoiceParam", (h, i, i, i), i),
                ("eciSetDictionaryPath", (h, ctypes.c_char_p), i),
                ("eciAddTextUtf8", (h, ctypes.c_char_p, ctypes.c_size_t, i), i),
                ("eciSynthesize", (h,), i), ("eciSynchronize", (h,), i),
                ("eciRegisterCallback", (h, self.callback_type, h), None),
                ("eciSetOutputBuffer", (h, i, ctypes.POINTER(ctypes.c_int16)), i)):
            function = getattr(self.lib, name)
            function.argtypes, function.restype = args, result
        self.buffer = (ctypes.c_int16 * 2400)()
        self.audio = bytearray()
        self.receive = self.callback_type(self._receive)

    def _receive(self, _handle, message, value, _data):
        if message == 0:
            self.audio += ctypes.string_at(self.buffer, value * 2)
        return 1

    def speak(self, language, text, *, pitch=65, speed=50, parameters=None, hertz=0,
              dictionaries=None, mode=0):
        handle = self.lib.eciNewEx(language)
        assert handle
        try:
            self.lib.eciRegisterCallback(handle, self.receive, None)
            assert self.lib.eciSetOutputBuffer(handle, len(self.buffer), self.buffer) > 0
            # The module's defaults with the Reed preset.
            for parameter, value in ((0x1003, 1), (5, 1), (0x100b, 0), (3, 0), (11, 0),
                                     (0x1015, 0), (0x1016, 0), (0x100c, 0), (0x101b, 2),
                                     (0x101c, 0), (0x101d, 0), (0x1010, 0), (0x100d, 50),
                                     (0x100e, 0), (0x100f, 0), (0x1008, pitch), (0x1009, 30),
                                     (0x100a, 100), (0x1007, speed),
                                     *(parameters or {}).items()):
                assert self.lib.eciSetParam(handle, parameter, value) >= 0, hex(parameter)
            if dictionaries:
                assert self.lib.eciSetDictionaryPath(handle, os.fsencode(dictionaries))
            if hertz:
                assert self.lib.eciSetParam(handle, 8, 1) >= 0
                assert self.lib.eciSetVoiceParam(handle, 0, 2, hertz) >= 0
                assert self.lib.eciSetParam(handle, 8, 0) >= 0
            self.audio = bytearray()
            data = text.encode("utf-8")
            assert self.lib.eciAddTextUtf8(handle, data, len(data), mode)
            assert self.lib.eciSynthesize(handle) > 0 and self.lib.eciSynchronize(handle)
            return without_first_silence(bytes(self.audio))
        finally:
            self.lib.eciDelete(handle)


SENTENCES = {
    "en-US": (0x10000, "Good morning. The weather is fine today."),
    "en-GB": (0x10001, "Good morning. The weather is fine today."),
    "es-ES": (0x20000, "Buenos días. Hoy hace buen tiempo en la ciudad."),
    "es-MX": (0x20001, "Buenos días. Hoy hace buen tiempo en la ciudad."),
    "fr-FR": (0x30000, "Bonjour. Il fait beau aujourd'hui."),
    "fr-CA": (0x30001, "Bonjour. Il fait beau aujourd'hui."),
    "de-DE": (0x40000, "Guten Morgen. Das Wetter ist heute schön."),
    "it-IT": (0x50000, "Buongiorno. Oggi il tempo è bello."),
    "zh-CN": (0x60000, "早上好。今天天气很好。"),
    "pt-BR": (0x70000, "Bom dia. Hoje o tempo está bom."),
    "ja-JP": (0x80000, "おはようございます。今日はいい天気です。"),
    "fi-FI": (0x90000, "Hyvää huomenta. Tänään on kaunis sää."),
    "ko-KR": (0xa0000, "안녕하세요. 오늘은 날씨가 좋습니다."),
    "el-GR": (0x120000, "Καλημέρα. Σήμερα ο καιρός είναι καλός."),
    "an-ES": (0x130000, "Buen diya. Hue fa buen orache en a ciudat."),
    "ca-ES": (0x140000, "Bon dia. Avui fa bon temps a la ciutat."),
}
TEXT = "The quick brown fox jumps over the lazy dog."
PHRASES = ("The man who lives in the house near the old church goes to the market "
           "every morning to buy some bread.")


class Settings:
    """The module's --settings command, for a person with an own home folder."""

    def __init__(self, binary, home):
        self.binary = binary
        self.environment = {**os.environ, "HOME": str(home),
                            "XDG_CONFIG_HOME": str(home / "config")}
        self.environment.pop("XDG_DATA_HOME", None)
        self.file = home / "config/speech-voices/reloq.conf"

    def run(self, *words):
        return subprocess.run([self.binary, "--settings", *words], env=self.environment,
                              capture_output=True, text=True, timeout=30)

    def change(self, name, value):
        result = self.run(name, *str(value).split())
        assert result.returncode == 0 and not result.stderr, (name, value, result)
        assert result.stdout.startswith(name + " is "), result.stdout
        return result.stdout

    def refuse(self, *words):
        before = self.file.read_bytes() if self.file.exists() else None
        result = self.run(*words)
        assert result.returncode == 2 and not result.stdout and result.stderr, (words, result)
        assert (self.file.read_bytes() if self.file.exists() else None) == before, words
        return result.stderr


def read_options(binary):
    rows = subprocess.run([binary, "--options"], capture_output=True, text=True,
                          timeout=30, check=True).stdout.splitlines()
    options = {}
    for row in rows:
        name, kind, least, most, default, words = row.split("\t")
        words = words.split(",") if words else []
        assert kind in ("number", "words", "file") and name not in options, row
        assert (kind == "words") == bool(words), row
        least, most = int(least), int(most)
        assert default == "own" or least <= int(default) <= most, row
        if kind == "words":
            assert most - least + 1 == len(words), row
        options[name] = (kind, least, most, default, words)
    return options


def check_settings(binary, config, direct, dictionaries):
    """Every setting, changed while the module runs."""
    options = read_options(binary)
    print(f"speechd: {len(options)} settings", flush=True)
    documented = {line.lstrip("#").split()[0] for line in Path(config).read_text().splitlines()
                  if line and not line.startswith("# ") and line != "#"}
    assert documented <= set(options), documented - set(options)
    for name in options:
        general = name.replace(name[15:16], "1") if name.startswith("EqualizerFilter") else name
        assert (general if not name.startswith("AcousticTiming-") else "AcousticTiming-de-DE") in documented, name
    heard = set()

    with tempfile.TemporaryDirectory(prefix="reloq-settings-") as directory:
        home = Path(directory)
        settings = Settings(binary, home)
        listed = settings.run()
        assert listed.returncode == 0 and not listed.stderr, listed
        assert [line.split(" is ")[0] for line in listed.stdout.splitlines()] == list(options)
        assert not settings.file.exists(), "listing must not write"
        module = start(binary, config, settings.environment)
        german = "Guten Morgen, wie geht es dir?"

        def check(name, value, parameters=None, *, text=TEXT, language="en-US", others=(),
                  other_parameters=None, command="SPEAK", differs=True, **direct_options):
            """The setting is heard in the next message, and gone in the one after."""
            module.set(language=language)
            for other, its_value in others:
                settings.change(other, its_value)
            before = module.speak(text, command)[0]
            answer = settings.change(name, value)
            after, metadata, _, event = module.speak(text, command)
            assert event == "702 END" and after, (name, value, event)
            assert (after != before) == differs, (name, value, "nothing changed" if differs else "changed")
            if direct and parameters is not None:
                wanted = direct.speak(SENTENCES[language][0], text,
                                      parameters={**(other_parameters or {}), **parameters},
                                      **direct_options)
                assert after == wanted, (name, value, "is not the engine's own rendering")
            settings.change(name, "default")
            assert module.speak(text, command)[0] == before, (name, "default does not restore")
            for other, _ in others:
                settings.change(other, "default")
            module.set(language="en-US")
            heard.add(name)
            return after, metadata, answer

        try:
            plain = module.speak(TEXT)[0]
            if direct:
                assert plain == direct.speak(0x10000, TEXT), "the defaults changed the sound"

            print("speechd: voice settings", flush=True)
            for rate, code in ((8000, 0), (16000, 3), (22050, 2), (32000, 4), (44100, 5), (48000, 6)):
                _, metadata, _ = check("SampleRate", rate, {5: code})
                assert metadata["sample_rate"] == rate, metadata
                assert metadata["num_samples"] <= rate // 20
            for value in (0, 90):
                check("HeadSize", value, {0x100d: value})
            check("Roughness", 60, {0x100e: 60})
            check("Breathiness", 70, {0x100f: 70})
            check("Inflection", 80, {0x1009: 80})
            settings.change("Breathiness", 0)
            module.set(synthesis_voice="Shelly (American English)")
            still = module.speak(TEXT)[0]
            settings.change("Breathiness", "own")
            assert module.speak(TEXT)[0] != still, "own is the preset's value"
            module.set(synthesis_voice="NULL")

            print("speechd: rate and pitch settings", flush=True)
            for value in (100, 300, 6000):
                check("RateWPM", value, {0x1017: value})
            check("PitchHertz", 200, {}, hertz=200)
            check("PitchHertz", 60, {}, hertz=60)
            # The highest pitch there can be, rather than no speech at all.
            answer = check("PitchHertz", 24000, {}, hertz=5512)[2]
            assert "the highest pitch is 5512" in answer, answer
            settings.change("RateWPM", 200)
            settings.change("PitchHertz", 150)
            fixed = module.speak(TEXT)[0]
            module.set(rate="70", pitch="40")
            assert module.speak(TEXT)[0] == fixed, "a fixed rate and pitch follow no one"
            module.set(cap_let_recogn="spell")
            low, high = (module.speak(letter, "CHAR")[0] for letter in "aA")
            assert low != high, "a capital is higher with a fixed pitch too"
            module.set(rate="0", pitch="0")
            settings.change("RateWPM", 0)
            settings.change("PitchHertz", 0)
            check("CapitalPitchChange", 35, {0x1008: 100}, text="A", command="CHAR", mode=1)
            check("CapitalPitchChange", 0, {}, text="A", command="CHAR", mode=1)
            module.set(cap_let_recogn="none", rate="100")
            check("RateBoost", "yes", {0x1007: 250})
            module.set(rate="0")

            print("speechd: reading settings", flush=True)
            check("PitchDeclination", 4, {0x1036: 4}, text=PHRASES)
            check("PauseMode", "end", {0x100c: 1})
            check("PauseMode", "always", {0x100c: 2}, text="One, two, three. Four, five.")
            check("PauseMode", 2, {0x100c: 2}, text="One, two, three. Four, five.")
            check("OriginalQuestions", "yes", {0x1015: 1}, text="What time is it?")
            check("PhrasePrediction", "on", {11: 1}, text=PHRASES)
            check("MellowMode", 1, {0x1016: 1}, others=[("SampleRate", 22050)], other_parameters={5: 2})
            assert "It is heard from 16000 on" in settings.change("MellowMode", "yes")
            settings.change("MellowMode", "no")
            check("AbbreviationDictionary", "no", {3: 1}, text="Dr. Smith lives on Main St.")
            check("WordSegmentation", "yes", {0x101c: 1}, text="The webbrowser opens the testfile.")
            check("CamelCase", "yes", {0x101d: 1}, text="myWordCount and fileName")
            module.set(punctuation_mode="all")
            check("SmartSymbols", "yes", {0x1038: 1}, text=",,")
            check("SmartEmoji", "yes", {0x1038: 2}, text="😀😀")
            module.set(punctuation_mode="none")
            markup = "Call from <say-as interpret-as='telephone'>Rahul Tomar</say-as>"
            ignored = check("IgnoreSSML", "yes", text=markup)[0]
            if direct:
                assert ignored == direct.speak(0x10000, "Call from Rahul Tomar")

            print("speechd: equalizer", flush=True)
            flat = {0x1018: 12, 0x1019: 12, 0x101a: 12}
            on = [("Equalizer", "yes")]
            for value, (low, middle, high) in (("warm", (4, 0, -1)), ("bright", (-1, 0, 4)),
                                               ("smooth", (0, -1, -4))):
                check("EqualizerPreset", value,
                      {0x1018: 12 + low, 0x1019: 12 + middle, 0x101a: 12 + high}, others=on)
            check("Equalizer", "yes", {0x1018: 16, 0x1019: 12, 0x101a: 11},
                  others=[("EqualizerPreset", "warm")])
            custom = [*on, ("EqualizerPreset", "custom")]
            for number, name in enumerate(("EqualizerBass", "EqualizerMid", "EqualizerTreble")):
                for value in (-12, 7, 12):
                    check(name, value, {**flat, 0x1018 + number: 12 + value}, others=custom)
            check("EqualizerPreset", "custom", {**flat, 0x1018: 18},
                  others=[*on, ("EqualizerBass", 6)])
            assert "Equalizer is yes" in settings.change("EqualizerBass", 3)
            settings.change("EqualizerBass", "default")
            for number, frequency in enumerate((125, 500, 1200, 3000, 6000)):
                name, base = f"EqualizerFilter{number + 1}", 0x1020 + 4 * number
                wide = [*on, ("SampleRate", 22050)]
                base_parameters = {5: 2, base: 1, base + 1: frequency, base + 2: 12, base + 3: 100}
                check(name, "yes", {base + 2: 24}, others=[*wide, (name + "Gain", 12)],
                      other_parameters=base_parameters)
                check(name + "Gain", -9, {base + 2: 3}, others=[*wide, (name, "yes")],
                      other_parameters=base_parameters)
                loud = [*wide, (name, "yes"), (name + "Gain", 12)]
                loud_parameters = {**base_parameters, base + 2: 24}
                check(name + "Frequency", 2000 + number, {base + 1: 2000 + number}, others=loud,
                      other_parameters=loud_parameters)
                check(name + "Width", 350, {base + 3: 350}, others=loud, other_parameters=loud_parameters)
            settings.change("EqualizerFilter5", "yes")
            assert "is below 5512" in settings.run("EqualizerFilter5").stdout
            settings.change("EqualizerFilter5", "no")
            assert module.speak(TEXT)[0] == plain

            print("speechd: acoustic timing for each language", flush=True)
            check("AcousticTiming", 5, {0x101b: 1})
            check("AcousticTiming", 1, {0x101b: 0}, language="es-ES", text=SENTENCES["es-ES"][1])
            for language, (_, sentence) in SENTENCES.items():
                original = language in ("es-ES", "el-GR", "an-ES", "ca-ES")
                check("AcousticTiming-" + language, 1 if original else 5,
                      {0x101b: 0 if original else 1}, language=language, text=sentence)
            settings.change("AcousticTiming-de-DE", 5)
            assert module.speak(TEXT)[0] == plain, "another language's timing changes nothing here"
            settings.change("AcousticTiming", 5)
            settings.change("AcousticTiming-en-US", 1)
            assert module.speak(TEXT)[0] == plain, "a language's own timing comes first"
            for name in ("AcousticTiming", "AcousticTiming-de-DE", "AcousticTiming-en-US"):
                settings.change(name, "default")

            print("speechd: ECI tags", flush=True)
            tagged = "Hello `vb95 there, `[.1tEst] (you)."
            spaced_out = module.speak(tagged)[0]
            if direct:
                assert spaced_out == direct.speak(0x10000, "Hello  vb95 there,  [.1tEst] (you).")
            check("VoiceTags", "yes", {0x100b: 1}, text=tagged)
            module.set(punctuation_mode="all")
            harmless = module.speak(tagged)[0]
            if direct:
                assert harmless == direct.speak(0x10000, tagged), "tags must be read when they are off"
            check("VoiceTags", "yes", {0x100b: 1}, text=tagged)
            answer = settings.change("VoiceTags", "yes")
            assert "SymbolsPreproc" in answer, answer
            module.speak("`vfg200 `vb95 `vh90 `da1 `pp1 `vs120 `l4 Hallo.")
            assert module.speak(TEXT)[0] == plain, "a message's tags end with it"
            paused = module.speak("`p500 Hello.")[0]
            assert paused[:8000] == bytes(8000), "a pause asked for is heard"
            settings.change("VoiceTags", "no")
            module.set(punctuation_mode="none")

            print("speechd: files, their order, and wrong lines", flush=True)
            own_config = home / "module.conf"
            own_config.write_text("# mine\n\nHeadSize 20\nRoughness 40\n")
            second = start(binary, str(own_config), settings.environment)
            try:
                settings.change("HeadSize", 80)
                both = second.speak(TEXT)[0]
                if direct:
                    assert both == direct.speak(0x10000, TEXT, parameters={0x100d: 80, 0x100e: 40})
                settings.change("HeadSize", "default")
                module_only = second.speak(TEXT)[0]
                assert module_only != both
                own_config.write_text("HeadSize = 21\n")
                changed = second.speak(TEXT)[0]
                if direct:
                    assert changed == direct.speak(0x10000, TEXT, parameters={0x100d: 21})
                settings.file.write_text("# kept\n\nHeadSize 500\nEqualizer maybe\nNothing 1\nRoughness 30\n")
                rough = second.speak(TEXT)[0]
                if direct:
                    assert rough == direct.speak(0x10000, TEXT, parameters={0x100d: 21, 0x100e: 30})
                changed_debug = settings.run("Debug", "yes")
                assert changed_debug.returncode == 0 and "HeadSize 500" in changed_debug.stderr, changed_debug
                assert second.speak(TEXT)[0] == rough
                assert settings.file.read_text().startswith("# kept\n\nHeadSize 500\n"), settings.file.read_text()
                settings.file.unlink()
                assert second.speak(TEXT)[0] == changed, "a removed file is noticed"
            finally:
                assert second.close() == 0
            errors = second.process.stderr.read().decode("utf-8", "replace")
            assert "HeadSize can be a number from 0 to 100, or default" in errors, errors
            assert "Equalizer can be no or yes" in errors and "Nothing" in errors, errors
            assert "read the settings" in errors, errors
            heard.add("Debug")
            for name in ("Roughness", "PitchDeclination"):
                settings.change(name, 50)
            assert module.speak(PHRASES)[0] != module.speak(TEXT)[0] != plain
            reset = settings.run("--reset")
            assert reset.returncode == 0 and "back to what it was at first" in reset.stdout, reset
            assert module.speak(TEXT)[0] == plain

            print("speechd: wrong values are refused", flush=True)
            for name, (kind, least, most, _, words) in options.items():
                if kind == "file":
                    continue
                if kind == "words":
                    allowed = " or ".join((", ".join(words[:-1]), words[-1]))
                    wrong = ["loud", "77", "-1", "1x"]
                else:
                    allowed = f"a number from {least} to {most}"
                    wrong = ["loud", str(least - 1), str(most + 1), "1x", "1.5"]
                for value in wrong:
                    message = settings.refuse(name, value)
                    assert f"{name} can be {allowed}" in message, (name, value, message)
            assert "There is no setting called Loudness" in settings.refuse("Loudness", "3")
            assert "DictionaryDirectory can be a folder" in settings.refuse("DictionaryDirectory", "/nonexistent")
            assert "ENUmain.dic" in settings.refuse("DictionaryDirectory", str(home))
            if not Path("/usr/local/share/reloq-c/dictionaries").exists():
                assert "not installed" in settings.refuse("CommunityDictionaries", "yes")
                # In a file it is reported, and the voice goes on without them.
                own_config.write_text("CommunityDictionaries 1\n")
                second = start(binary, str(own_config), settings.environment)
                assert second.speak(TEXT)[0] == plain and second.close() == 0
                errors = second.process.stderr.read().decode("utf-8", "replace")
                assert "community dictionaries are not installed" in errors, errors
            helped = settings.run("--help")
            assert helped.returncode == 0 and "reloq-settings SETTING VALUE" in helped.stdout
            assert module.speak(TEXT)[0] == plain

            print("speechd: your own dictionaries", flush=True)
            own = home / "my dictionaries"
            own.mkdir()
            volume = own / "ENUmain.dic"
            volume.write_bytes(b"radioWave\t`[.1tEst]\nradio\t`[.1fUn]\n")
            where = str(own.resolve())
            check("DictionaryDirectory", own, {}, text="The radioWave.", dictionaries=where)
            check("CamelDictionaryPriority", "no", {0x101f: 1}, text="The radioWave.",
                  others=[("DictionaryDirectory", own), ("CamelCase", "yes")],
                  other_parameters={0x101d: 1}, dictionaries=where)
            settings.change("DictionaryDirectory", own)
            entry = module.speak("The radioWave.")[0]
            volume.write_bytes(b"radioWave\t`[.1fUn]\n")
            assert module.speak("The radioWave.")[0] != entry, "a changed dictionary is read again"
            settings.change("DictionaryDirectory", "none")
            assert module.speak(german)[0] and module.speak(TEXT)[0] == plain
        finally:
            assert module.close() == 0
        errors = module.process.stderr.read().decode("utf-8", "replace")
        assert "could not" not in errors, errors

        if dictionaries:
            print("speechd: the community's dictionaries, below the module's prefix", flush=True)
            installed = home / "prefix/libexec/speech-dispatcher-modules/sd_reloq"
            installed.parent.mkdir(parents=True)
            shutil.copy2(binary, installed)
            community = home / "prefix/share/reloq-c/dictionaries"
            community.mkdir(parents=True)
            for volume in Path(dictionaries).glob("*.dic"):
                shutil.copy(volume, community)
            (community / ".reloq-context-origin").write_bytes(b"RELOQ-CONTEXT-1\nC=1\n")
            settings.binary = str(installed)
            module = start(str(installed), config, settings.environment)
            try:
                where = str(community.resolve())
                check("CommunityDictionaries", "yes", {}, text="The nginx server.", dictionaries=where)
                check("CommunityDictionaries", "yes", {}, text="Der Browser und der Download.",
                      language="de-DE", dictionaries=where)
                settings.change("CommunityDictionaries", "yes")
                first = module.speak("The radioWave of nginx.")[0]
                settings.change("DictionaryDirectory", own)
                assert module.speak("The radioWave of nginx.")[0] != first, "your own come first"
            finally:
                assert module.close() == 0
            errors = module.process.stderr.read().decode("utf-8", "replace")
            assert "could not" not in errors and "not installed" not in errors, errors
            untested = set(options) - heard
            assert not untested, f"settings that nothing tested: {sorted(untested)}"


def check_speed(binary, config, direct):
    """All languages, how soon they are heard, and how soon they stop."""
    def milliseconds(values):
        return f"{statistics.median(values) * 1000:.1f} ms, at most {max(values) * 1000:.1f}"

    with tempfile.TemporaryDirectory(prefix="reloq-speed-") as directory:
        environment = {**os.environ, "HOME": directory, "XDG_CONFIG_HOME": directory}
        for idle, title in ((0, "at once after the start"), (4, "after four idle seconds")):
            module = start(binary, config, environment)
            try:
                time.sleep(idle)
                times, sounds = [], set()
                for language, (dialect, sentence) in SENTENCES.items():
                    module.set(language=language)
                    audio, _, _, event = module.speak(sentence)
                    assert event == "702 END" and len(audio) > 11025 and peak(audio) > 2000, language
                    if direct:
                        assert audio == direct.speak(dialect, sentence), language
                    assert audio[:2] != b"\0\0", (language, "silence before the first sound")
                    assert module.first_samples <= 256, (language, module.first_samples)
                    times.append(module.first_sound)
                    sounds.add(audio)
                assert len(sounds) == 16
                print(f"speechd: first sound of each new language, {title}: {milliseconds(times)}", flush=True)
                limit = max(times)
            finally:
                assert module.close() == 0
        assert limit < 2 * SLOWEST, limit

        module = start(binary, config, environment)
        try:
            time.sleep(1)
            for title, text, command in (("a letter", "a", "CHAR"), ("a sentence", TEXT, "SPEAK"),
                                         ("a text of 20000 letters", PHRASES * 200, "SPEAK")):
                times = []
                for _ in range(15):
                    module.speak(text, command, interrupt="STOP" if len(text) > 1000 else None)
                    times.append(module.first_sound)
                print(f"speechd: first sound of {title}: {milliseconds(times)}", flush=True)
                assert statistics.median(times) < SLOWEST, times
            times = []
            for number in range(20):
                name = ("Reed", "Shelly", "Bobby", "Grandpa")[number % 4]
                language = ("American English", "German")[number % 2]
                module.set(synthesis_voice=f"{name} ({language})")
                module.speak(TEXT)
                times.append(module.first_sound)
            print(f"speechd: first sound after changing voice and language: {milliseconds(times)}", flush=True)
            assert statistics.median(times) < SLOWEST, times
            module.set(synthesis_voice="NULL")
            for title, at_once in (("while speaking", False), ("before the first sound", True)):
                times = []
                for _ in range(20):
                    _, _, _, event = module.speak(PHRASES * 200, interrupt="STOP", at_once=at_once)
                    assert event == "703 STOP"
                    times.append(module.stop_time)
                print(f"speechd: from STOP to silence {title}: {milliseconds(times)}", flush=True)
                assert statistics.median(times) < SLOWEST, times
            again = module.speak(TEXT)[0]
            if direct:
                assert again == direct.speak(0x10000, TEXT), "speech after stops must be unaffected"
            # A client that does not wait for the end of a message.
            module.send(b"SPEAK\none\n.\nSPEAK\ntwo\n.\n")
            ended = 0
            while ended < 2:
                ended += module.read_line() == b"702 END\n"
        finally:
            assert module.close() == 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("module", type=Path)
    parser.add_argument("config", type=Path)
    parser.add_argument("--library", type=Path,
                        help="libreloq_eci.so for sample-exact comparisons")
    parser.add_argument("--dictionaries", type=Path,
                        help="the community dictionaries, to test them as installed")
    args = parser.parse_args()
    binary, config = str(args.module.resolve()), str(args.config.resolve())

    module = start(binary, config)
    try:
        print("speechd: voices", flush=True)
        voices = module.list_voices()
        names = [voice[0] for voice in voices]
        assert len(voices) == 16 * 8 and len(set(names)) == len(names), len(voices)
        assert ["Reed (American English)", "en-US", "none"] in voices
        assert ["Shelly (German)", "de-DE", "none"] in voices
        assert ["Reed (Central Catalan)", "ca-ES", "none"] in voices
        assert ["Grandpa (Aragonese)", "an-ES", "none"] in voices
        assert {voice[1] for voice in voices} == {
            "en-US", "en-GB", "es-ES", "es-MX", "fr-FR", "fr-CA", "de-DE", "it-IT",
            "zh-CN", "pt-BR", "ja-JP", "fi-FI", "ko-KR", "el-GR", "an-ES", "ca-ES"}

        print("speechd: plain speech", flush=True)
        text = "The quick brown fox jumps over the lazy dog."
        audio, metadata, marks, event = module.speak(text)
        assert event == "702 END" and marks == []
        assert (metadata["bits"], metadata["num_channels"], metadata["sample_rate"]) == (16, 1, 11025), metadata
        assert audio and len(audio) % 2 == 0
        direct = Direct(args.library) if args.library else None
        if direct:
            assert audio == direct.speak(0x10000, text), "module speech differs from direct synthesis"

        print("speechd: punctuation none keeps sentence punctuation only", flush=True)
        symbols, _, _, _ = module.speak("Files # and @ folders, it's done.")
        spaced, _, _, _ = module.speak("Files   and   folders, it's done.")
        assert symbols == spaced
        if direct:
            assert spaced == direct.speak(0x10000, "Files   and   folders, it's done.")
        module.set(punctuation_mode="all")
        named, _, _, _ = module.speak("Files # and @ folders, it's done.")
        assert named != spaced
        module.set(punctuation_mode="none")

        print("speechd: rate, pitch, range and volume", flush=True)
        module.set(rate="100")
        fast, _, _, _ = module.speak(text)
        module.set(rate="-100")
        slow, _, _, _ = module.speak(text)
        assert len(fast) < len(audio) < len(slow), (len(fast), len(audio), len(slow))
        if direct:
            assert fast == direct.speak(0x10000, text, speed=150)
        module.set(rate="0", pitch="60")
        pitched, _, _, _ = module.speak(text)
        assert pitched != audio
        if direct:
            assert pitched == direct.speak(0x10000, text, pitch=65 + 60 * 35 // 100)
        module.set(pitch="0", pitch_range="60")
        ranged, _, _, _ = module.speak(text)
        assert ranged != audio
        module.set(pitch_range="0", volume="-60")
        quiet, _, _, _ = module.speak(text)
        assert peak(quiet) < peak(audio) * 0.6, (peak(quiet), peak(audio))
        module.set(volume="0")

        print("speechd: languages and named voices", flush=True)
        module.set(language="de")
        german, _, _, event = module.speak("Guten Morgen, wie geht es dir?")
        assert event == "702 END" and german
        if direct:
            assert german == direct.speak(0x40000, "Guten Morgen, wie geht es dir?")
        module.set(synthesis_voice="Shelly (German)", language="en-US")
        shelly, _, _, _ = module.speak("Guten Morgen, wie geht es dir?")
        assert shelly and shelly != german
        module.set(synthesis_voice="NULL", voice="female1", language="de-DE")
        female, _, _, _ = module.speak("Guten Morgen, wie geht es dir?")
        assert female == shelly
        module.set(voice="male1", language="zh-TW")
        mandarin, _, _, event = module.speak("你好，世界。")
        assert event == "702 END" and mandarin
        module.set(language="ja")
        japanese, _, _, _ = module.speak("こんにちは。")
        module.set(language="el")
        greek, _, _, _ = module.speak("Καλημέρα.")
        assert japanese and greek
        module.set(language="xx-YY")
        unknown, _, _, _ = module.speak("Καλημέρα.")
        assert unknown == greek, "an unsupported language must keep the current one"
        module.set(language="en-GB")
        british, _, _, _ = module.speak(text)
        module.set(language="en")
        still_british, _, _, _ = module.speak(text)
        assert british == still_british, "a bare language keeps the current variant"
        module.set(language="en-US")

        literal_call = "Call from <say-as interpret-as='telephone'>Rahul Tomar</say-as>"
        assert module.speak(literal_call)[0] != module.speak("Call from Rahul Tomar")[0]
        print("speechd: SSML marks and entities", flush=True)
        ssml = ('<speak>The <mark name="first"/>quick &amp; brown '
                '<mark name="second"/>fox &#x41;.</speak>')
        marked, _, marks, event = module.speak(ssml)
        assert event == "702 END" and marks == ["first", "second"], marks
        if direct:
            # "&" is a symbol that punctuation mode none filters.
            assert marked == direct.speak(0x10000, " The quick   brown fox A. ")

        print("speechd: characters, keys, spelling and capitals", flush=True)
        small, _, _, _ = module.speak("a", "CHAR")
        capital, _, _, _ = module.speak("A", "CHAR")
        assert small and small == capital
        key, _, _, _ = module.speak("a", "KEY")
        assert key == small
        shifted, _, _, _ = module.speak("shift_a", "KEY")
        assert shifted and shifted != small
        module.set(cap_let_recogn="spell")
        raised, _, _, _ = module.speak("A", "CHAR")
        assert raised != small and abs(len(raised) - len(small)) < 100
        module.set(cap_let_recogn="icon")
        _, _, _, event = module.speak("Hello World and NASA", "SPEAK")
        assert module.icons == ["capital", "capital", "capital"], module.icons
        module.set(cap_let_recogn="none")
        module.set(spelling_mode="on")
        spelled, _, _, _ = module.speak("ab")
        module.set(spelling_mode="off")
        word, _, _, _ = module.speak("ab")
        assert spelled != word

        print("speechd: sound icons", flush=True)
        silent, _, _, event = module.speak("message", "SOUND_ICON")
        assert event == "702 END" and silent == b"" and module.icons == ["message"]

        print("speechd: unusual text", flush=True)
        literal, _, _, event = module.speak("NULL")
        assert event == "702 END" and literal
        # Malformed UTF-8 must neither crash the module nor stall it.
        module.send(b"SPEAK\n")
        module.expect(b"202 OK RECEIVING MESSAGE\n")
        module.send(b"caf\xc3\xa9 bad \xff\xfe \xe2\x82 bytes\n.\n")
        while module.read_line() not in (b"702 END\n", b"703 STOP\n"):
            pass

        print("speechd: stop and recovery", flush=True)
        long_text = "This sentence keeps the engine busy for a while. " * 60
        full, _, _, _ = module.speak(long_text)
        stopped, _, _, event = module.speak(long_text, interrupt="STOP")
        assert event == "703 STOP" and len(stopped) < len(full) // 2, (len(stopped), len(full))
        again, _, _, event = module.speak(text)
        assert event == "702 END" and again == audio, "speech after a stop must be unaffected"

        print("speechd: pause at Speech Dispatcher's own mark", flush=True)
        pausable = "".join(f'<mark name="__spd_{n}"/>Sentence number {n}. ' for n in range(40))
        _, _, marks, event = module.speak(f"<speak>{pausable}</speak>", interrupt="PAUSE")
        assert event == "704 PAUSE" and marks and marks[-1].startswith("__spd_"), (event, marks[-3:])
        assert len(marks) < 40
        again, _, _, event = module.speak(text)
        assert event == "702 END" and again == audio
    finally:
        assert module.close() == 0

    print("speechd: configuration file", flush=True)
    with tempfile.TemporaryDirectory(prefix="reloq-speechd-") as directory:
        custom = Path(directory, "reloq.conf")
        custom.write_text("SmartSymbols 1\nSmartEmoji 1\n")
        module = start(binary, str(custom))
        try:
            module.set(punctuation_mode="all")
            for raw, spoken in ((",,", "2 comma"), ("😀😀", "2 😀")):
                counted = module.speak(raw)[0]
                assert counted and counted == module.speak(spoken)[0], raw
        finally:
            assert module.close() == 0
        custom.write_text("IgnoreSSML 1\n")
        module = start(binary, str(custom))
        try:
            clean = module.speak("Call from Rahul Tomar")[0]
            assert clean and module.speak(literal_call)[0] == clean
            embedded = literal_call.replace("<", "&lt;").replace(">", "&gt;")
            assert module.speak("<speak>" + embedded + "</speak>")[0] == module.speak("<speak>Call from Rahul Tomar</speak>")[0]
            assert module.speak(ssml)[2] == ["first", "second"]
        finally:
            assert module.close() == 0
        custom.write_text("SampleRate 22050\nPauseMode 7\nNoSuchSetting 1\n"
                          'DictionaryDirectory "/nonexistent/reloq"\n')
        module = start(binary, str(custom))
        try:
            wide, metadata, _, event = module.speak(text)
            assert event == "702 END" and metadata["sample_rate"] == 22050
            assert len(wide) > len(audio) * 1.8
        finally:
            assert module.close() == 0
        errors = module.process.stderr.read().decode("utf-8", "replace")
        assert "PauseMode 7" in errors and "NoSuchSetting" in errors, errors
        assert "/nonexistent/reloq" in errors, errors
        # The configuration switch must affect real module output without
        # changing duration, and the default restores the original contour.
        pitch_text = 'A longer sentence with several different words should stay understandable throughout the passage.'
        samples = []
        for setting in (100, 4, 100):
            custom.write_text(f'PitchDeclination {setting}\n', encoding='utf8')
            module = start(binary, str(custom))
            try:
                pcm, _, _, event = module.speak(pitch_text)
                assert event == '702 END' and pcm
                samples.append(pcm)
            finally:
                assert module.close() == 0
        assert samples[0] == samples[2] and samples[0] != samples[1]
        assert abs(len(samples[0]) - len(samples[1])) < 100
        # A missing configuration file is not an error.
        module = start(binary, os.path.join(directory, "missing.conf"))
        assert module.close() == 0
    check_settings(binary, config, direct, args.dictionaries)
    check_speed(binary, config, direct)
    print("speechd: all checks passed")


if __name__ == "__main__":
    main()
