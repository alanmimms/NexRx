All three cores use **Fair-Rite `BN-43-2402**` (`2843002402`, $A_L
\approx 1,280\ \text{nH/turn}^2$, 1.7–1.8 mm holes) wound with **#30
AWG enameled magnet wire** (single- or heavy-build; Kynar wire-wrap
wire is too thick for these turn counts). Each full U-turn through
both apertures counts as **1 turn**, with both leads exiting the same
face of the core.

### Quick Reference

| Ref | Function | Turns | Wire | 1.8 MHz $X_L$ | Extra Parts |
| --- | --- | --- | --- | --- | --- |
| **`TH1`** | 0° Hybrid (`50 Ω` $\rightarrow$ two `100 Ω`) | **7T bifilar** (14 passes/hole) | Two-color #30 magnet, 8–10 TPI | 709 Ω / half | **200 Ω** `R_ISO` across `OUT_A`–`OUT_B`; **100 nF** DC block before `CT` |
| **`T101`, `T102**` | `100 Ω` SE $\rightarrow$ `25 Ω` floating diff. | **6T primary : 3T secondary** (9 passes/hole) | #30 magnet | 521 Ω primary | None (downstream 10 kΩ `+1V65bias` resistors provide DC bias) |

---

### 1. `TH1` — 0° Hybrid Splitter (1 Core)

1. **Twist:** Take two contrasting colors of #30 AWG magnet wire
   (e.g., Red = Wire A, Green = Wire B) and twist evenly at **8–10
   twists per inch**.
2. **Wind:** Pass the twisted pair through both holes **7 times**
   (~12.6 cm wire length, ~34–38% hole fill).
3. **Terminate & Phase:**
* **Center Tap (`CT`):** Join **Wire A Finish** + **Wire B Start**
  (verify with a DMM so you do not tie Start-to-Start). Connect `CT`
  to the 50 Ω LNA output through a **100 nF** DC-blocking capacitor.
* **`OUT_A` (100 Ω):** **Wire A Start** $\rightarrow$ routes directly
  to `T101` primary Start.
* **`OUT_B` (100 Ω):** **Wire B Finish** $\rightarrow$ routes directly
  to `T102` primary Start.


4. **Isolation Resistor (`R_ISO`):** Solder a **200 Ω** thin-film SMD
   resistor (0402/0603) directly across the `OUT_A` and `OUT_B` pads
   with minimal trace length.

---

### 2. `T101` & `T102` — OSD Step-Down Transformers (2 Identical Cores)

1. **Wind Primary (6 turns):** Pass a single #30 AWG magnet wire
   through both holes **6 times** (~10.8 cm wire length). Mark one
   lead **Start (dot)** and the other **Finish**.
2. **Wind Secondary (3 turns):** Pass a second #30 AWG wire through
   the same two holes **3 times** directly over/alongside the primary
   for tight coupling at 30 MHz (~24% total hole fill). Mark **Start
   (dot)** and **Finish**.
* *Optional tighter-coupling method:* Twist 3 strands (trifilar) and
  wind **3 turns**; join Strand 1 Finish to Strand 2 Start for the 6T
  primary, and use Strand 3 as the isolated 3T secondary.


3. **Terminate (Identical on Both Cores):**
* **Primary Start (dot):** Connects to **`OUT_A`** (`T101`) or
  **`OUT_B`** (`T102`).
* **Primary Finish:** Connects directly to **GND**.
* **Secondary Start (dot):** Connects to **`rf+`** of its OSD.
* **Secondary Finish:** Connects to **`rf-`** of its OSD.



### Layout Reminders

* Keep the 100 Ω traces from `TH1` (`OUT_A`, `OUT_B`) to `T101` and
  `T102` as short and symmetrical as possible over an unbroken Layer 2
  ground plane.
* Leave **2–3 mm** clearance between cores and rotate `T101` and
  `T102` **90°** relative to each other if space allows.
* Leave an unpopulated 0402 pad from `CT` to GND (and/or across
  `R_ISO`) in case a small C0G compensation cap (4.7–15 pF) is needed
  above 20 MHz after a NanoVNA sweep.
