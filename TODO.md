  3. For hardware DVT5 bench testing / DVT6:
      • Inspect OSD1 IN3 components (C931, C934, C933, R909, R910, U902 pins 10/11, U901..U905 decoupling) for a
      solder/balance fault, and consider powering the OSD switches (SN74CBTLV3125) from a quiet LDO (+3.3VA or
      dedicated LDO) rather than the LMR51430 digital +3.3V rail.
      • To make ISG visible on DVT5, reduce the R1204..R1207 divider (e.g. -70 to -80 dB instead of -134.7 dB -> -55
      to -65 dBm / S9) and note MS7 requires either a fractional MS3 on PLLB or a fractional MS0..MS5 pin (e.g.
      CLK1/CLK2/CLK4/CLK5) to place ISG at an arbitrary offset away from f_LO0/f_LO1.


  • On DVT5b (bench):
      • Terminate /Filters/in in 50 Ω (either by fixing the T-pad switch control polarity on U402..U702 with a 50 Ω
      load/antenna on the RF input, or temporarily loading the U402-side of C102 with 50 Ω to GND). Removing the
      open-circuit reflection should significantly cut the bounce-back through BPF3.
      • Investigate the 32 dB asymmetry (LO1 -> OSD0 is -18 dBFS vs LO0 -> OSD1 at -50 dBFS): check OSD1's switch
      common-mode bias (1.65 V), decoupling, and CLK3/CPLD symmetry vs OSD0.
      • ISG amplitude: -75.4 dBFS (+30 dB over the River floor at PGA = +28 dB) is already plenty clean once pulsing
      and LO bleed-through are fixed; swapping the two 100 kΩ resistors to 10 kΩ later would add another +20 dB if
      you want stronger test signals at lower PGA.

  • On Next PCB Rev (DVT6):
      • Shared 40 MHz TCXO for STM32 HSE and Si5351C (already planned in fw/boards/nexrx/nexrx.dts:286-288) removes
      the crystal-vs-TCXO frequency slip in hardware.
      • Replace direct T101 split with an isolated 2-way 0° splitter (Wilkinson/hybrid transformer, 20–30 dB port-to-
      port isolation) or separate per-OSD buffer/LNA stages so LO kickback from one OSD cannot cross directly into
      the other OSD and consume ADC headroom.
