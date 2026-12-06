# NexRx Low-Noise 5.0V Power Supply Design Notes

## 1. Design Requirements & Target Application
* **Application:** NexRx HF Receiver (1 MHz to 30 MHz passband)
* **Input Rail:** 4.0V DC
* **Output Rail:** 5.0V DC regulated, < 50 mA total load current
* **PCB Stackup:** 6-layer board
* **Noise Constraints:**
  * Eliminate magnetic stray near-field (H-field) radiation by
    avoiding inductors and magnetic DC-DC converters.
  * Suppress electric (E-field) switching transients and conducted
    ripple across 1–30 MHz.
  * Keep switching spurs off amateur HF bands by locking clock
    harmonics to exact integer megahertz multiples.

---

## 2. Final Power Architecture
To achieve maximum noise rejection at low cost without magnetics, the
circuit uses an **open-loop 2× switched-capacitor voltage doubler**
followed by a **two-stage passive RC filter + Zener clamp** feeding a
**TI TPS7A20 low-noise LDO**:

```text
[4.0V Rail] ──► [Input RC Damper] ──► [2× Charge Pump (~7.6V @ 50mA)] ──► [2-Stage RC Filter + 5.6V Clamp (~5.5V)] ──► [TPS7A20 LDO] ──► [5.0V Quiet Rail]
```

### Why Open-Loop 2× Doubler + TPS7A20?
* **No Regulation Loop Jitter:** Unlike regulated charge pumps that
  pulse-skip or modulate switch resistance (creating broadband
  sidebands), an unregulated 2× doubler runs at a fixed 50% duty cycle
  with predictable harmonic lines.
* **High Voltage Headroom for Passive Filtering:** Doubling 4.0V
  yields ~7.6V at 50 mA (~130 mW total dissipation across the drop).
  Because the **TPS7A20** loses active PSRR at 1–30 MHz, this ~2.6V
  headroom allows a deep two-stage RC low-pass filter to provide
  **>115 dB of passive attenuation at 1 MHz** before the LDO.
* **Integer-MHz Harmonic Placement:** Driving the doubler with a **1
  MHz or 2 MHz CMOS clock** places spurs strictly on integer MHz
  frequencies (`1.000, 2.000 ... 30.000 MHz`), avoiding amateur HF
  allocations.

---

## 3. Circuit Stages & Component Values

### Stage 1: 4.0V Input Isolation Filter
Prevents reverse-conducted charge-pump switching spikes from polluting
the main 4.0V rail:
* **Series Resistor:** $2.2\ \Omega$
* **Shunt Capacitors:** $4.7\ \mu\text{F}$ (16V X7R) in parallel with
  $100\ \text{nF}$ (50V C0G/NP0) placed right at the charge pump `VIN`
  pin.

### Stage 2: Unregulated 2× Charge Pump
* **IC Options:** **TI LM2662** / **LM2663** ($R_{\text{OUT}} \approx
  3.5\ \Omega$, 8-SOIC) or **MAX660** ($R_{\text{OUT}} \approx 6.5\
  \Omega$, 8-SOIC/8-MSOP), wired in positive voltage doubler
  configuration.
* **Clocking:** Drive the `OSC` pin with a clean **1 MHz or 2 MHz CMOS
  square wave** (e.g., from an MCU timer or Si5351 output) rather than
  relying on the lower-frequency internal oscillator.
* **Flying & Output Capacitors:** $2.2\ \mu\text{F}$ (16V or 25V X7R)
  for $C_{\text{FLY}}$ and $C_{\text{OUT}}$.

### Stage 3: Two-Stage Passive RC Filter & Overvoltage Clamp
Drops ~7.6V down to ~5.5V at 50 mA while protecting the TPS7A20 (which
has a **6.0V max recommended input** / 6.5V abs max) during light-load
startup or standby:
* **RC Pole 1 ($f_c \approx 1.1\ \text{kHz}$):**
  * **Series Resistor:** $15\ \Omega$ (drops ~750 mV at 50 mA)
  * **Shunt Capacitors:** $10\ \mu\text{F}$ (16V X7R) + $100\
    \text{nF}$ (50V C0G/NP0)
* **RC Pole 2 ($f_c \approx 1.1\ \text{kHz}$) + Clamp:**
  * **Series Resistor:** $15\ \Omega$ (drops ~830 mV at 55.5 mA
    combined load + bleed)
  * **Shunt Capacitors:** $10\ \mu\text{F}$ (16V X7R) + $10\
    \text{nF}$ (50V C0G/NP0)
  * **Overvoltage Protection & Bleed:** **5.6V Zener diode** (e.g.,
    BZT52C5V6 or MMSZ5232B) in parallel with a **$1\ \text{k}\Omega$
    bleed resistor** (~5.5 mA) to GND at the LDO input node.

### Stage 4: Final 5.0V Low-Noise LDO
* **Regulator:** **TI TPS7A2050** (fixed 5.0V, SOT23-5, $7\
  \mu\text{V}_{\text{RMS}}$ output noise).
* **Output Decoupling:** $2.2\ \mu\text{F}$–$4.7\ \mu\text{F}$
  (10V/16V X7R) in parallel with **$10\ \text{nF}$ (50V C0G/NP0)**
  placed directly across the `OUT` and `GND` pins to shunt residual
  10–30 MHz energy.

---

## 4. 6-Layer PCB Layout & Grounding Rules

1. **Physical Partitioning:** Place the entire charge-pump and filter
   section at the outer edge of the PCB near the power entry, as far
   as possible from the HF front-end, bandpass filters, quadrature
   detectors, and ADCs.
2. **Minimize Flying Capacitor Loop Area:** Place $C_{\text{FLY}}$
   within 1 mm of the `C+` and `C-` pins on Layer 1 with **zero vias**
   in the high-$dI/dt$ loop to eliminate stray magnetic loop
   radiation. Keep `C+` and `C-` copper pours narrow and never route
   sensitive traces directly underneath them on adjacent layers.
3. **Never Isolate Ground with Resistors or Capacitors:** Do **not**
   connect a local ground island to Layers 2 or 5 through an RC
   network—doing so creates common-mode ground bounce that turns the
   island into a 1–30 MHz radiator.
4. **Proper Local Ground Island Stitching:**
   * Keep internal ground planes (Layers 2 and 5) **solid and
     unbroken** underneath the supply circuit.
   * Pour a small local Layer 1 ground island under the charge pump
     and its immediate capacitors (`CIN`, `CFLY`, `COUT`) so
     high-$dI/dt$ switching currents circulate locally on Layer 1.
   * Stitch that Layer 1 island **directly** to Layers 2 and 5 with
     multiple low-inductance vias (clustered at a single star-tie edge
     away from the RF section or stitched cleanly around the island
     perimeter).
   * Apply all series filtering impedance strictly in the **positive
     supply lines**, keeping ground at a single low-impedance 0V
     reference.
5. **Optional RF Shield Can:** Surround the charge pump and pre-filter
   section with a grounded solder-down tinplate shield fence/can
   stitched into Layer 2 GND if additional $E$-field containment is
   desired.


# New version

Vishay `Si1016CX-T1-GE3`, two `RB520S30_R1_00001`, and `TPS7a1901` and
the filters required to kill the harmonics and noise.

    +3.3VD ──┬──[ FB1: BLM18EG101TZ1D ]──[ R1: 1.0R ] ──┬──► +3.3V_FILT
             │                                │
          [C1: 10uF]                       [C2: 10uF] + [C3: 100nF X7R]
             │                                │
            GND                              GND

                                     +3.3V_FILT
                                         │
                                         ├─── Pin 4 (S2: P-Ch Source)
                                         │
      STM32 TIM1_CH1N ──[ R2: 68R ]──► Pin 5 (G2: P-Ch Gate)
                                         │    [ U1: Vishay Si1016CX-T1-GE3 ]
                                         ├─── Pin 3 (D2: P-Ch Drain) ──┐
                                         │                             ├──► SW_NODE
                                         ├─── Pin 6 (D1: N-Ch Drain) ──┘
      STM32 TIM1_CH1  ──[ R3: 68R ]──► Pin 2 (G1: N-Ch Gate)
                                         │
                                         ├─── Pin 1 (S1: N-Ch Source)
                                         │
                                        GND (Local Layer 1 Island)

      +3.3V_FILT ──► [ D1: RB520S30 ] ──┬──► [ D2: RB520S30 ] ──┬──► V_PUMP (~5.65V @ 50mA)
                       (A -> K)         │      (A -> K)         │
                                   [ C5: 2.2uF ]             [ C6: 4.7uF ] + [ C7: 100nF C0G ]
                                     (C_FLY)                    │
                                        │                      GND
                                     SW_NODE

      V_PUMP ──[ R4: 2.2R ]──┬──[ R5: 2.2R ]──┬──► V_LDO_IN (~5.40V @ 55mA)
                             │                │
                        [C8: 10uF]       [C10: 10uF] + [C11: 100nF C0G] + [C12: 1nF C0G]
                      + [C9: 100nF]           │
                             │               GND
                            GND

      V_LDO_IN ──┬──► Pin 8 (IN)    [ U2: TI TPS7A1901DRBR ]    Pin 1 (OUT) ──┬──► +5.0VA
                 └──► Pin 5 (EN)    (3x3mm VSON-8 w/ Thermal Pad)             │
                                                                        [ R6: 100k 0.1% ]
                      Pin 4 (GND) ──► GND                                     │
                      Thermal Pad ──► GND (Stitched)            Pin 2 (FB) ───┼──[ C15: 10nF C0G ]──┐
                      Pins 3,6,7  ──► NC (Leave Floating)                     │                     │
                                                                        [ R7: 33.2k 0.1% ]          │
                                                                              │                     │
                                                                             GND                   GND
      +5.0VA ──┬──[ C13: 10uF X7R ] ──► GND
               └──[ C14: 10nF C0G ] ──► GND
