# High-Level Flow

Two 4-channel ADCs (TLV320ADC5140) stream 32-bit TDM words (24-bit
MSB-aligned) into `SAI2_Block_B` (OSD0, slots 0–3) and `SAI2_Block_A`
(OSD1, slots 0–3) via circular ping-pong DMA.

The path branches inside `OSDCapture::processHalf()` depending on
`rawStreamEnabled`:

* Normal SDR path (`STREAM_BASEBAND_IQ`): 8-channel demux, LO/spur
  notching, ±offset frequency shift, FLL, and coherent OSD0+OSD1 I/Q
  combining happen on the STM32, producing a 192-frame 2-channel I/Q
  packet (1568 B) sent over USB Bulk IN to the app's SPSC ring buffer
  and `DSPEngine`.

* Raw 8-channel capture path (`STREAM_RAW_OSD8`): STM32 skips I/Q math
  and packs all 8 sign-extended channels into a 6176 B USB packet
  routed directly to `RawIQRecorder` (bypassing `receiveBuffer` and
  `DSPEngine`).

## Stage 1: ADC / SAI2 / Circular Ping-Pong DMA (STM32)

* `fw/src/OSDCapture.cpp`

    * `osd0DmaBuf[2][768]` and `osd1DmaBuf[2][768]` (L147-L151):
      Non-cached SRAM1 ping-pong buffers filled by DMA1 Stream 0
      (`SAI2_Block_B->DR`) and DMA1 Stream 1 (`SAI2_Block_A->DR`);
      each half holds 192 samples × 4 TDM slots (32-bit words).

    * `onDma0Callback()` (L156-L166): DMA ISR callback on Stream 0
      (OSD1 Stream 1 runs synchronously with no separate ISR). Maps
      `DMA_STATUS_BLOCK` → half 0 and `DMA_STATUS_COMPLETE` → half 1,
      calling `OSDCapture::onDMABufferComplete()`.

    * `OSDCapture::onDMABufferComplete()` (L688-L698): Enqueues
      `halfIndex` into `osdHalfMsgq` (L144) if streaming is active.


## Stage 2: STM32 8-Channel Unpack, On-Chip I/Q Math, Framing & USB Bulk IN

* `fw/src/OSDCapture.cpp`

    * `OSDCapture::pumpThread()` (L700-L709): High-priority thread
      dequeuing `halfIdx` from `osdHalfMsgq` and calling
      `OSDCapture::processHalf()`.

    * `OSDCapture::processHalf()` (L711-L1132):

        * Invalidates D-cache for `osd0DmaBuf[halfIndex]` and
          `osd1DmaBuf[halfIndex]` (L717-L718).

        * If `rawStreamEnabled` (L725-L800): Sign-extends all 8
          channels (>> 8), interleaves OSD0[0..3], OSD1[0..3] into
          `usbBufferA`/`usbBufferB` with `IQPacketHeader`
          (`STREAM_RAW_OSD8`, 6176 B), calls `header->finalize()`,
          submits via `USBManager::submitStreamPacket()`, and calls
          `AGCManager::processReflex()`.

        * If `!rawStreamEnabled` (L803-L1132):

            * Unpacks all 8 channels (>> 8) (L860-L868).

            * Demuxes 4-phase (IN1, -IN2) or 8-phase (IN1 + (IN3 -
              IN4)/√2, -(IN2 + (IN3 + IN4)/√2)) into (`i0`, `q0`) and
              (`i1`, `q1`) (L904-L914).

            * Applies DMA-timed PGA notch state scaling via
              `scaleOsd0Notches() / scaleOsd1Notches()` (L278-L292,
              L922-L938).

            * Runs 2-stage double-precision LO bleed notches via
              `applyComplexNotch2()` (L115-L134, L944-L945) and 1-
              stage float spur notches via `applyComplexNotch1F()`
              (L104-L112, L959-L965).

            * Shifts OSD0 down and OSD1 up by `offsetHz` (L968-L978).

            * Phase-aligns and combines OSD0/OSD1, clamps to 24-bit
              signed via `roundClamp24()` (L136-L139, L991-L1020), and
              writes interleaved `int32_t` I/Q pairs into
              `usbBufferA`/`usbBufferB` (`STREAM_BASEBAND_IQ`, 1568
              B).

            * Updates clock-ratio FLL (`updateShiftDelta()`,
              L262-L266, L1033-L1057) and adaptive OSD0/OSD1 phase
              alignment (L1060-L1102).

            * Calls `header->finalize()`,
              `USBManager::submitStreamPacket()`, and
              `AGCManager::processReflex()`.

* `fw/src/AGCManager.cpp` (invoked once per half-buffer; no-op in MANUAL)

    * `AGCManager::processReflex()` (L86-L138) → `setTotalGain()`
      (L140-L162) → `applyHardwareGain()` (L164-L171) →
      `OSDCapture::setPGAGain()` → `applyPGAGainTimed()`
      (`fw/src/OSDCapture.cpp`:L366-L391).

* `common/WireProtocol.hpp` (included via `fw/src/IQPacketHeader.hpp`)

    * `IQPacketHeader::finalize()` (L160-L168) → `computeHeaderCRC()`
      (L155-L158) → `computeCRC16()` (L11-L25).

* `fw/src/USBManager.cpp`

    * `USBManager::submitStreamPacket()` (L539-L569): Allocates a
      `net_buf` from `iqStreamPool` (8 × 6400 B, L50-L51), copies
      packet bytes, tags Bulk IN EP 0x81 via `getStreamInEp()`
      (L278-L284), sets ZLP if exact MPS multiple, and queues to UDC
      via `usbd_ep_enqueue()`.

    * `nexrxVendorRequestHandler()` (L327-L359): Releases completed
      stream IN `net_buf` via `net_buf_unref()` (L357).

## Stage 3: Host USB Bulk IN Reassembly & Ring Buffer Demux (app/)

* `app/src/USBDeviceHandle.cpp`
    * `USBDeviceHandle::eventLoop()` (L214-L227): Dedicated `libusb`
      event thread calling `libusb_handle_events_timeout_completed()`,
      which invokes async transfer callbacks.

* `app/src/USBStreamClient.cpp`

    * `USBStreamClient::transferCallback()` (L116-L124): Static
      `libusb` callback for the 16 in-flight 16 KB Bulk IN transfers;
      dispatches to `handleTransferComplete()`.

    * `USBStreamClient::handleTransferComplete()` (L126-L155): Feeds
      `xfer->buffer` bytes into `iqAccum.feed()` and immediately
      resubmits the `libusb_transfer`.

* `common/WireProtocol.hpp`

    * `IQFrameAccumulator::feed()` (L324-L350) →
      `IQFrameAccumulator::drain()` (L354-L410): Reassembles framed
      packets across 512 B USB transfers, validates
      magic/version/header CRC via `IQPacketHeader::isHeaderValid()`
      (L170-L176) and `detail::findMagicOffset()` (L183-L194), and
      invokes the decoded packet callback.

* `app/src/USBStreamClient.cpp`
    * USBStreamClient::handleDecodedPacket() (L162-L205):
        * Demux branch A (STREAM_RAW_OSD8) (L163-L169): Calls rawPacketCallback(hdr, samples) and returns.
        * Demux branch B (STREAM_BASEBAND_IQ) (L171-L205): Tracks sequence gaps and pushes each IQFrame (i, q,
        sequence, timestampNS) into the SPSC ring buffer receiveBuffer (writePos/readPos, 65,536 frames).
    * USBStreamClient::read() (L207-L216): Pops one IQFrame from receiveBuffer.


## Stage 4A: Raw 8-Channel Capture Path (`STREAM_RAW_OSD8`)

* `app/src/RawIQRecorder.cpp` (wired via `rawPacketCallback` in
  `app/src/GUIEngine.cpp`:L409-L411)

    * `RawIQRecorder::onRawPacket()` (L173-L214): Copies the 192 × 8
      `int32_t` block into the 512-slot ring under `ringMutex` and
      signals `ringCv`.

    * `RawIQRecorder::writerLoop()` (L216-L272): Dequeues each slot,
      left-shifts 24-bit values (<< 8) into `pcmScratch`, and writes
      8-channel 32-bit PCM to the WAV file.


## Stage 4B: Host Baseband I/Q Ring, Tuning, Decimation & Demod (`STREAM_BASEBAND_IQ`)

* `app/src/TwinConn.cpp`

    * `TwinConn::receiveLoop()` (L199-L205) → `TwinConn::pollFrames()`
      (L160-L197): Drains up to 2048 `IQFrame`s per call from
      `USBStreamClient::read()` into `frameBuffer` and calls
      `frameCallback(frame)` (wired to `DSPEngine::processIQFrame()`
      at `app/src/GUIEngine.cpp`:L408).

* `twin/src/transport/IQFrame.hpp`
    * `IQFrame::toFloat()` (L68-L70) → `IQSample::toFloat()`
      (L36-L41): Normalizes 24-bit signed `int32_t` I/Q by `1.0f / 8388607.0f`.

* `app/src/DSPEngine.cpp`

    * `DSPEngine::processIQFrame()` (L123-L215):

        * Converts to `float` via `frame.toFloat()`.

        * Writes raw `float` I/Q to `iqBuffer` (1024-sample FFT ring,
          L128-L131) and `passbandHistoryRing` (64 s history ring,
          L134-L136).

        * Applies digital RF gain (L154-L156) and complex NCO tuning
          shift (`tuneCos/tuneSin`, L163-L184).

        * Runs 2:1 25-tap Hamming-sinc anti-aliasing FIR decimation
          (96 ksps → 48 ksps via `decimHistoryI/decimHistoryQ`,
          L187-L203).

        * Calls `BasebandFilter::process()`, `Demodulator::process()`,
          and `audioBuffer.write()` (L205-L211).

    * `DSPEngine::computeSpectrum()` (L241-L268) →
      `DSPEngine::fftInPlace()` (L217-L239): Reads `iqBuffer` ring for
      windowed 1024-point complex FFT.

* `app/src/BasebandFilter.cpp`

    * `BasebandFilter::process()` (L110-L221): Complex FIR bandpass
      and optional complex FIR notch filtering at 48 ksps (with
      crossfade helpers `processOldBandpass()` / `processOldNotch()`
      during retune).

* `app/src/Demodulator.hpp`

    * `Demodulator::process()` (L92-L213): Mode demodulation (255-tap
      Hilbert phasing USB/LSB, AM envelope, CW BFO, NFM `atan2`
      discriminator, or BYPASS), followed by `applyBandpassFilter()` /
      `processBiquad()` (L321-L326, L356-L361) and `applyAudioAgc()`
      (L257-L276).

* `app/src/RateAdaptiveBuffer.hpp`

    * `RateAdaptiveBuffer::write()` (L95-L121): Lock-free SPSC write
      of 48 ksps demodulated `float` audio (`DSPEngine::audioBuffer`).

    * `RateAdaptiveBuffer::read()` (L237-L267) → `readDirect()`
      (L207-L226), `readWithStretch()` (L312-L362), or
      `readWithSkip()` (L367-L400): Lock-free SPSC read with
      clock-drift adaptation.

* `app/src/AudioEngine.cpp` (final consumer)

    * ``AudioEngine::dataCallback()` (L117-L120) →
      `AudioEngine::processAudio()` (L122-L157): Invokes `appCallback`
      (wired at `app/src/GUIEngine.cpp`:L46-L62) to pull frames from
      `dsp.getAudioBuffer().read()`.

