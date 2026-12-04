"""Host regression: compile the firmware VAD and exercise silence, speech and release."""
from array import array
from ctypes import CDLL, c_bool, c_int16, c_int, POINTER
from pathlib import Path
import subprocess, tempfile, sys, wave

root = Path(__file__).resolve().parents[1] / 'components/voice_gate'
with tempfile.TemporaryDirectory() as tmp:
    lib = Path(tmp) / 'gate.so'
    sources = [root / 'voice_gate.c', *sorted((root/'webrtc').rglob('*.c'))]
    subprocess.run(['cc', '-std=c99', '-fwrapv', '-fPIC', '-shared', '-O2', '-DWEBRTC_POSIX',
                    '-I', str(root), *map(str, sources), '-pthread', '-o', str(lib)], check=True)
    gate = CDLL(str(lib))
    gate.voice_gate_reset.argtypes = [c_int]
    gate.voice_gate_reset.restype = gate.voice_gate_update.restype = gate.voice_gate_finished.restype = c_bool
    gate.voice_gate_update.argtypes = [POINTER(c_int16)]
    assert not gate.voice_gate_reset(44100)
    for rate in (16000, 24000):
        assert gate.voice_gate_reset(rate)
        frame = (c_int16 * (rate // 50))()
        assert not any(gate.voice_gate_update(frame) for _ in range(500))
    for name in sys.argv[1:]:
        with wave.open(name) as w:
            rate = w.getframerate()
            assert w.getnchannels() == 1 and w.getsampwidth() == 2
            pcm = array('h', w.readframes(w.getnframes()))
        assert gate.voice_gate_reset(rate)
        n = rate // 50
        frame_type = c_int16 * n
        silent = frame_type()
        assert not any(gate.voice_gate_update(silent) for _ in range(100))
        hits = [gate.voice_gate_update(frame_type(*pcm[i:i+n])) for i in range(0, len(pcm)-n+1, n)]
        assert any(hits), name
        for _ in range(170): gate.voice_gate_update(silent)
        assert gate.voice_gate_finished(), name
        print(Path(name).name, 'trigger at', hits.index(True)*20, 'ms; tail closed')
    print('Silence passed at 16/24 kHz')
