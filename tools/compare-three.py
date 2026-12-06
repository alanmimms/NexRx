import wave, numpy as np
from scipy import signal

files = [
    ("Hub + Wall-Wart", "./20261205-174114.wav"),
    ("Laptop Direct USB", "./20261205-from-laptop.wav"),
    ("VUSB -> 3.3V Bridged", "./NEW_VUSB_3V3_CAPTURE.wav"),  # <-- replace filename
]

def loadWav(path):
    with wave.open(path, "rb") as w:
        fs, nch, nframes = w.getframerate(), w.getnchannels(), w.getnframes()
        raw = w.readframes(nframes)
        f32 = np.frombuffer(raw, dtype="<f4")
        data = (f32 if (np.all(np.isfinite(f32)) and np.max(np.abs(f32)) <= 10.0) else np.frombuffer(raw, dtype="<i4") / 2147483648.0).reshape(nframes, nch).astype(np.float64)
    return fs, data

for label, path in files:
    fs, data = loadWav(path)
    nframes, nch = data.shape
    t = np.arange(nframes) / fs
    print(f"=== {label} ({path}: {fs} Hz, {nframes/fs:.2f} s) ===")
    for ch in [0, 4, 7]:
        dc = np.mean(data[:, ch])
        m120 = np.abs(np.mean((data[:, ch] - dc) * np.exp(-1j * 2.0 * np.pi * 120.0 * t)) * 2.0)
        m2000 = np.abs(np.mean((data[:, ch] - dc) * np.exp(-1j * 2.0 * np.pi * 2000.0 * t)) * 2.0)
        print(f"  Ch {ch}: 120Hz={m120:.7f} | 2000Hz={m2000:.7f}")
    bNotch, aNotch = signal.iirnotch(24000.0, 30.0, fs=fs)
    sosBp = signal.butter(4, [18000.0, 30000.0], btype="bandpass", fs=fs, output="sos")
    rms0 = np.sqrt(np.mean(signal.sosfilt(sosBp, signal.filtfilt(bNotch, aNotch, data[:, 0]))**2))
    rms4 = np.sqrt(np.mean(signal.sosfilt(sosBp, signal.filtfilt(bNotch, aNotch, data[:, 4]))**2))
    print(f"  18-30kHz RMS (24k notched): Ch0={rms0:.7f} | Ch4={rms4:.7f}")
    s = np.sqrt(0.5)
    wI = np.array([1.0, 0.0, s, -s])
    wQ = np.array([0.0, 1.0, s,  s])
    iq0 = (data[:, 0:4] @ wI) + 1j * (data[:, 0:4] @ wQ)
    iq1 = (data[:, 4:8] @ wI) + 1j * (data[:, 4:8] @ wQ)
    freqs = np.fft.fftfreq(nframes, d=1.0/fs)
    sp0 = np.abs(np.fft.fft(iq0 * np.hanning(nframes))) / (nframes / 4.0)
    sp1 = np.abs(np.fft.fft(iq1 * np.hanning(nframes))) / (nframes / 4.0)
    mNeg = (freqs >= -24020.0) & (freqs <= -23980.0)
    mPos = (freqs >= +23980.0) & (freqs <= +24020.0)
    i0 = np.argmax(sp0[mNeg])
    i1 = np.argmax(sp1[mPos])
    print(f"  OSD0 IQ -24k peak: {freqs[mNeg][i0]:+10.3f} Hz (amp={sp0[mNeg][i0]:.7f})")
    print(f"  OSD1 IQ +24k peak: {freqs[mPos][i1]:+10.3f} Hz (amp={sp1[mPos][i1]:.7f})")
