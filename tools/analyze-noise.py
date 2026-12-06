#!/usr/bin/env python3
import argparse
import os
import matplotlib.pyplot as plt
import numpy as np
from scipy import signal
from scipy.io import wavfile

import struct
import wave


# Derived from 96 ksps sample rate and 48 kHz Nyquist limit
defaultSampleRateHz = 96000.0
nyquistDivisor = 2.0
defaultNyquistHz = defaultSampleRateHz / nyquistDivisor
defaultWelchNperseg = 4096
defaultStftNperseg = 1024
defaultStftOverlapRatio = 0.75
defaultEnvelopeMaxHz = 10.0
defaultCombScanStepHz = 1000.0
defaultDoubletOffsetHz = 600.0
defaultDoubletTolHz = 120.0
defaultOsd0Channels = [0, 1, 2, 3]
defaultOsd1Channels = [4, 5, 6, 7]


def loadWavNormalized(wavPath):
  with wave.open(wavPath, "rb") as wavFile:
    numChannels = wavFile.getnchannels()
    sampleWidth = wavFile.getsampwidth()
    sampleRate = wavFile.getframerate()
    numFrames = wavFile.getnframes()
    rawBytes = wavFile.readframes(numFrames)

  totalSamples = numFrames * numChannels
  if sampleWidth == 1:
    rawArr = np.frombuffer(rawBytes, dtype=np.uint8).astype(np.float64)
    normData = (rawArr - 128.0) / 128.0
  elif sampleWidth == 2:
    rawArr = np.frombuffer(rawBytes, dtype="<i2").astype(np.float64)
    normData = rawArr / 32768.0
  elif sampleWidth == 3:
    # Unpack 24-bit little-endian signed samples into int32
    unpackedVals = []
    for i in range(0, len(rawBytes), 3):
      b0, b1, b2 = rawBytes[i], rawBytes[i + 1], rawBytes[i + 2]
      signedVal = b0 | (b1 << 8) | (b2 << 16)
      if signedVal & 0x800000:
        signedVal -= 0x1000000
      unpackedVals.append(float(signedVal) / 8388608.0)
    normData = np.array(unpackedVals, dtype=np.float64)
  elif sampleWidth == 4:
      floatArr = np.frombuffer(rawBytes, dtype="<f4")
      maxAbsFloat = float(np.max(np.abs(floatArr))) if floatArr.size > 0 else 0.0

      if np.all(np.isfinite(floatArr)) and maxAbsFloat <= 10.0:
        normData = floatArr.astype(np.float64)
      else:
        intArr = np.frombuffer(rawBytes, dtype="<i4").astype(np.float64)
        normData = intArr / 2147483648.0

  else:
    raise ValueError(f"Unsupported WAV sample width: {sampleWidth} bytes")

  reshapedData = normData.reshape((numFrames, numChannels))
  return float(sampleRate), reshapedData


def computeWelchPsd(sigData, sampleRateHz, nperseg):
  effectiveSegLen = min(nperseg, len(sigData))
  freqsHz, psdVals = signal.welch(
    sigData,
    fs=sampleRateHz,
    nperseg=effectiveSegLen,
    noverlap=effectiveSegLen // 2,
    window="hann",
    scaling="density",
  )
  psdDb = 10.0 * np.log10(np.maximum(psdVals, 1e-20))
  return freqsHz, psdDb, psdVals


def measureSpurPulseRate(sigData, sampleRateHz, targetFreqHz, halfBandHz, stftNperseg):
  noverlap = int(stftNperseg * defaultStftOverlapRatio)
  stftFreqs, stftTimes, zxx = signal.stft(
    sigData,
    fs=sampleRateHz,
    nperseg=stftNperseg,
    noverlap=noverlap,
    window="hann",
  )
  magSpec = np.abs(zxx)
  binMask = np.abs(stftFreqs - targetFreqHz) <= halfBandHz
  if not np.any(binMask):
    nearestIdx = int(np.argmin(np.abs(stftFreqs - targetFreqHz)))
    binMask[nearestIdx] = True

  envelope = np.mean(magSpec[binMask, :], axis=0)
  dtSec = float(stftTimes[1] - stftTimes[0]) if len(stftTimes) > 1 else 1.0
  envRateHz = 1.0 / dtSec

  centeredEnv = envelope - np.mean(envelope)
  envLen = len(centeredEnv)
  envFreqs = np.fft.rfftfreq(envLen, d=dtSec)
  envMag = np.abs(np.fft.rfft(centeredEnv * np.hanning(envLen)))

  validMask = (envFreqs > 0.05) & (envFreqs <= defaultEnvelopeMaxHz)
  if np.any(validMask):
    bestIdx = int(np.argmax(envMag[validMask]))
    peakPulseHz = float(envFreqs[validMask][bestIdx])
    peakStrength = float(envMag[validMask][bestIdx])
  else:
    peakPulseHz = 0.0
    peakStrength = 0.0

  return stftTimes, envelope, peakPulseHz, peakStrength, envRateHz


def reportCombAndDoublets(freqsHz, psdDb, centerHz, halfSpanHz):
  spanMask = np.abs(freqsHz - centerHz) <= halfSpanHz
  subFreqs = freqsHz[spanMask]
  subPsd = psdDb[spanMask]
  if len(subFreqs) < 4:
    return

  prominenceDb = 3.0
  peakIndices, _ = signal.find_peaks(subPsd, prominence=prominenceDb)
  peakFreqs = subFreqs[peakIndices]
  peakMags = subPsd[peakIndices]

  print(f"Peaks found within +/-{halfSpanHz:.1f} Hz of {centerHz:.1f} Hz (prominence >= {prominenceDb:.1f} dB):")
  for i in range(len(peakFreqs)):
    diffPrevHz = (peakFreqs[i] - peakFreqs[i - 1]) if i > 0 else 0.0
    print(f"  f = {peakFreqs[i]:10.2f} Hz | PSD = {peakMags[i]:7.2f} dB/Hz | dF_prev = {diffPrevHz:7.2f} Hz")

  doubletPairs = []
  for i in range(len(peakFreqs)):
    for j in range(i + 1, len(peakFreqs)):
      spacingHz = abs(peakFreqs[j] - peakFreqs[i])
      if abs(spacingHz - defaultDoubletOffsetHz) <= defaultDoubletTolHz:
        doubletPairs.append((peakFreqs[i], peakFreqs[j], spacingHz))

  print(f"Candidate ~{defaultDoubletOffsetHz:.0f} Hz doublet pairs: {len(doubletPairs)}")
  for fLow, fHigh, spHz in doubletPairs[:10]:
    print(f"  Pair: {fLow:.2f} Hz & {fHigh:.2f} Hz (delta = {spHz:.2f} Hz)")


def summarizeChannelGroups(audioData, sampleRateHz, osd0Idx, osd1Idx, welchLen):
  numChannels = audioData.shape[1]
  psdMatrix = []
  freqsRef = None

  for chIdx in range(numChannels):
    fHz, psdDb, _ = computeWelchPsd(audioData[:, chIdx], sampleRateHz, welchLen)
    freqsRef = fHz
    psdMatrix.append(psdDb)

  psdArr = np.array(psdMatrix)
  valid0 = [c for c in osd0Idx if c < numChannels]
  valid1 = [c for c in osd1Idx if c < numChannels]

  mean0 = np.mean(psdArr[valid0, :], axis=0) if valid0 else np.zeros_like(freqsRef)
  mean1 = np.mean(psdArr[valid1, :], axis=0) if valid1 else np.zeros_like(freqsRef)
  diff1Minus0 = mean1 - mean0

  print(f"Mean PSD delta (OSD1 - OSD0) across full band: mean = {np.mean(diff1Minus0):+.2f} dB, max = {np.max(diff1Minus0):+.2f} dB")

  if valid0 and valid1:
    sig0 = np.mean(audioData[:, valid0], axis=1)
    sig1 = np.mean(audioData[:, valid1], axis=1)
    denom = np.linalg.norm(sig0) * np.linalg.norm(sig1)
    corrVal = float(np.dot(sig0, sig1) / denom) if denom > 0.0 else 0.0
    print(f"Normalized correlation between mean OSD0 and mean OSD1 waveforms: {corrVal:+.4f}")

  return freqsRef, psdArr, mean0, mean1


def saveDiagnosticPlots(
  outPrefix,
  audioData,
  sampleRateHz,
  freqsRef,
  mean0,
  mean1,
  osd0Idx,
  osd1Idx,
  stftNperseg,
  pulseTargetHz,
  pulseHalfBandHz,
):
  fig, axes = plt.subplots(3, 1, figsize=(11, 10), constrained_layout=True)

  axes[0].plot(freqsRef / 1000.0, mean0, label=f"OSD0 Mean (ch {osd0Idx})")
  axes[0].plot(freqsRef / 1000.0, mean1, label=f"OSD1 Mean (ch {osd1Idx})", alpha=0.85)
  axes[0].set_title("Averaged Welch PSD: OSD0 vs. OSD1")
  axes[0].set_xlabel("Frequency (kHz)")
  axes[0].set_ylabel("PSD (dB / Hz)")
  axes[0].legend()
  axes[0].grid(True, alpha=0.3)

  inspectCh = osd1Idx[0] if osd1Idx and osd1Idx[0] < audioData.shape[1] else 0
  noverlap = int(stftNperseg * defaultStftOverlapRatio)
  fSpec, tSpec, sxx = signal.spectrogram(
    audioData[:, inspectCh],
    fs=sampleRateHz,
    nperseg=stftNperseg,
    noverlap=noverlap,
    window="hann",
  )
  sxxDb = 10.0 * np.log10(np.maximum(sxx, 1e-20))
  axes[1].pcolormesh(tSpec, fSpec / 1000.0, sxxDb, shading="auto")
  axes[1].set_title(f"Spectrogram — Channel {inspectCh}")
  axes[1].set_xlabel("Time (s)")
  axes[1].set_ylabel("Frequency (kHz)")

  tEnv, envVals, peakHz, _, _ = measureSpurPulseRate(
    audioData[:, inspectCh],
    sampleRateHz,
    pulseTargetHz,
    pulseHalfBandHz,
    stftNperseg,
  )
  axes[2].plot(tEnv, envVals)
  axes[2].set_title(f"Spur Envelope Around {pulseTargetHz:.1f} Hz (+/-{pulseHalfBandHz:.0f} Hz) — Dominant Pulse ~ {peakHz:.2f} Hz")
  axes[2].set_xlabel("Time (s)")
  axes[2].set_ylabel("Envelope Magnitude")
  axes[2].grid(True, alpha=0.3)

  outPath = f"{outPrefix}-diagnostics.png"
  fig.savefig(outPath, dpi=150)
  plt.close(fig)
  print(f"Saved diagnostic plot to {outPath}")


def parseArgs():
  parser = argparse.ArgumentParser(description="Analyze 8-channel NexRx WAV capture for OSD noise and spur cadences.")
  parser.add_argument("wavFile", help="Path to 8-channel WAV file")
  parser.add_argument("--osd0", default="0,1,2,3", help="Comma-separated channel indices for OSD0")
  parser.add_argument("--osd1", default="4,5,6,7", help="Comma-separated channel indices for OSD1")
  parser.add_argument("--welchLen", type=int, default=defaultWelchNperseg, help="Welch FFT segment length")
  parser.add_argument("--stftLen", type=int, default=defaultStftNperseg, help="STFT window length")
  parser.add_argument("--centerHz", type=float, default=24000.0, help="Center baseband frequency (Hz) for peak/doublet scan")
  parser.add_argument("--spanHz", type=float, default=24000.0, help="Half-span (Hz) around centerHz for peak/doublet scan")
  parser.add_argument("--pulseTargetHz", type=float, default=12000.0, help="Baseband frequency (Hz) to inspect spur pulse rate")
  parser.add_argument("--pulseBandHz", type=float, default=150.0, help="Half-bandwidth (Hz) around pulseTargetHz for envelope")
  parser.add_argument("--noPlot", action="store_true", help="Skip saving diagnostic PNG plot")
  return parser.parse_args()


def main():
  args = parseArgs()
  sampleRateHz, audioData = loadWavNormalized(args.wavFile)
  numSamples, numChannels = audioData.shape
  durationSec = numSamples / sampleRateHz if sampleRateHz > 0.0 else 0.0
  fileBytes = os.path.getsize(args.wavFile)

  print(f"File: {args.wavFile} ({fileBytes / (1024.0 * 1024.0):.2f} MiB)")
  print(f"Sample Rate: {sampleRateHz:.1f} Hz | Channels: {numChannels} | Samples/Ch: {numSamples} | Duration: {durationSec:.3f} s")

  osd0Idx = [int(x.strip()) for x in args.osd0.split(",") if x.strip()]
  osd1Idx = [int(x.strip()) for x in args.osd1.split(",") if x.strip()]

  freqsRef, _, mean0, mean1 = summarizeChannelGroups(
    audioData,
    sampleRateHz,
    osd0Idx,
    osd1Idx,
    args.welchLen,
  )

  print("--- OSD1 Mean Spectrum Peak & Doublet Check ---")
  reportCombAndDoublets(freqsRef, mean1, args.centerHz, args.spanHz)

  for chIdx in range(numChannels):
    _, _, peakPulseHz, peakStrength, envRateHz = measureSpurPulseRate(
      audioData[:, chIdx],
      sampleRateHz,
      args.pulseTargetHz,
      args.pulseBandHz,
      args.stftLen,
    )
    print(f"Ch {chIdx} around {args.pulseTargetHz:.1f} Hz (env fs={envRateHz:.1f} Hz): peak pulse rate = {peakPulseHz:.2f} Hz (amp={peakStrength:.4f})")

  if not args.noPlot:
    basePrefix = os.path.splitext(args.wavFile)[0]
    saveDiagnosticPlots(
      basePrefix,
      audioData,
      sampleRateHz,
      freqsRef,
      mean0,
      mean1,
      osd0Idx,
      osd1Idx,
      args.stftLen,
      args.pulseTargetHz,
      args.pulseBandHz,
    )


if __name__ == "__main__":
  main()
