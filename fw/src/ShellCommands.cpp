#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <stdlib.h>
#include <string.h>

#include "CPLDDriver.hpp"
#include "Si5351Driver.hpp"
#include "LEDManager.hpp"
#include "TLV320ADC5140.hpp"
#include "OSDCapture.hpp"
#include "USBManager.hpp"
#include "FrontEndDriver.hpp"

namespace nexrx {

namespace {

/* =========================================================================
 * CPLD Shell Commands
 * ========================================================================= */

int cmdCPLDStatus(const struct shell* sh, size_t argc, char** argv) {
  ARG_UNUSED(argc);
  ARG_UNUSED(argv);

  bool configured = CPLDDriver::isConfigured();
  shell_print(sh, "CPLD Configuration (DONE pin): %s", configured ? "ASSERTED (High)" : "NOT DONE (Low)");

  for (int i = 0; i < 2; ++i) {
    uint32_t sig = 0;
    int retSig = CPLDDriver::readRegister(CPLDDriver::regSig, sig, i);
    uint32_t counter = CPLDDriver::getTCXOCounter(i);

    if (retSig == 0) {
      char sigStr[5] = {
        static_cast<char>((sig >> 24) & 0xFF),
        static_cast<char>((sig >> 16) & 0xFF),
        static_cast<char>((sig >> 8) & 0xFF),
        static_cast<char>(sig & 0xFF),
        '\0'
      };
      shell_print(sh, "CPLD[%d]: Sig=0x%08X (\"%s\", %s), TCXO Counter=%u",
                  i, sig, sigStr,
                  (sig == CPLDDriver::expectedSig) ? "VALID" : "MISMATCH",
                  counter);
    } else {
      shell_error(sh, "CPLD[%d]: SPI read failed (%d)", i, retSig);
    }
  }
  return 0;
}

int cmdCPLDRead(const struct shell* sh, size_t argc, char** argv) {
  if (argc < 3) {
    shell_error(sh, "Usage: cpld read <index: 0|1> <addr: hex/dec>");
    return -EINVAL;
  }
  int index = atoi(argv[1]);
  if (index < 0 || index > 1) {
    shell_error(sh, "CPLD index must be 0 or 1");
    return -EINVAL;
  }
  uint8_t addr = static_cast<uint8_t>(strtoul(argv[2], NULL, 0));
  uint32_t val = 0;
  int ret = CPLDDriver::readRegister(addr, val, index);
  if (ret != 0) {
    shell_error(sh, "Failed to read CPLD[%d] register 0x%02X: err %d", index, addr, ret);
    return ret;
  }
  shell_print(sh, "CPLD[%d] Reg[0x%02X] = 0x%08X (%u)", index, addr, val, val);
  return 0;
}

int cmdCPLDWrite(const struct shell* sh, size_t argc, char** argv) {
  if (argc < 4) {
    shell_error(sh, "Usage: cpld write <index: 0|1|-1> <addr: hex/dec> <data: hex/dec>");
    return -EINVAL;
  }
  int index = atoi(argv[1]);
  uint8_t addr = static_cast<uint8_t>(strtoul(argv[2], NULL, 0));
  uint32_t val = static_cast<uint32_t>(strtoul(argv[3], NULL, 0));

  int ret = CPLDDriver::writeRegister(addr, val, index);
  if (ret != 0) {
    shell_error(sh, "Failed to write CPLD register 0x%02X: err %d", addr, ret);
    return ret;
  }
  shell_print(sh, "Wrote 0x%08X to CPLD[%d] Reg[0x%02X]", val, index, addr);
  return 0;
}

int cmdCPLDProg(const struct shell* sh, size_t argc, char** argv) {
  ARG_UNUSED(argc);
  ARG_UNUSED(argv);
  shell_print(sh, "Programming default embedded bitstream to dual CPLDs...");
  bool ok = CPLDDriver::programDefaultBitstream();
  if (ok) {
    shell_print(sh, "CPLD bitstream programmed and verified successfully.");
  } else {
    shell_error(sh, "CPLD programming failed!");
  }
  return ok ? 0 : -EIO;
}

int cmdCPLDMode(const struct shell* sh, size_t argc, char** argv) {
  if (argc < 2) {
    shell_error(sh, "Usage: cpld mode <4|8>");
    return -EINVAL;
  }
  int mode = atoi(argv[1]);
  if (mode == 4) {
    CPLDDriver::setClockMode(true);
    shell_print(sh, "CPLD Clock Mode set to 4-Phase QSD");
  } else if (mode == 8) {
    CPLDDriver::setClockMode(false);
    shell_print(sh, "CPLD Clock Mode set to 8-Phase OSD");
  } else {
    shell_error(sh, "Invalid mode: %d. Use 4 for 4-phase or 8 for 8-phase.", mode);
    return -EINVAL;
  }
  return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(cpldSubCmds,
  SHELL_CMD_ARG(status, NULL, "Show CPLD configuration, signatures, and counters", cmdCPLDStatus, 1, 0),
  SHELL_CMD_ARG(read,   NULL, "Read 32-bit register: cpld read <0|1> <addr>",     cmdCPLDRead,   3, 0),
  SHELL_CMD_ARG(write,  NULL, "Write 32-bit register: cpld write <0|1|-1> <addr> <val>", cmdCPLDWrite, 4, 0),
  SHELL_CMD_ARG(prog,   NULL, "Reprogram dual CPLDs with default embedded bitstream", cmdCPLDProg, 1, 0),
  SHELL_CMD_ARG(mode,   NULL, "Set CPLD clock mode: cpld mode <4|8>",             cmdCPLDMode,   2, 0),
  SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(cpld, &cpldSubCmds, "NexRx Dual CPLD SPI Commands", NULL);

/* =========================================================================
 * Si5351 Shell Commands
 * ========================================================================= */

int cmdSi5351Status(const struct shell* sh, size_t argc, char** argv) {
  ARG_UNUSED(argc);
  ARG_UNUSED(argv);

  uint8_t status = 0;
  int ret = Si5351Driver::readStatus(status);
  if (ret != 0) {
    shell_error(sh, "Failed to read Si5351 status: err %d", ret);
    return ret;
  }

  bool sysInit   = (status & 0x80) != 0;
  bool lolB      = (status & 0x40) != 0;
  bool lolA      = (status & 0x20) != 0;
  bool clkinLos  = (status & 0x10) != 0;
  uint8_t revId  = status & 0x03;

  shell_print(sh, "Si5351 Status (Reg 0): 0x%02X", status);
  shell_print(sh, "  SYS_INIT:  %s", sysInit  ? "1 (Initializing)" : "0 (Ready)");
  shell_print(sh, "  LOL_B:     %s", lolB     ? "1 (PLLB UNLOCKED)" : "0 (PLLB LOCKED)");
  shell_print(sh, "  LOL_A:     %s", lolA     ? "1 (PLLA UNLOCKED)" : "0 (PLLA LOCKED)");
  shell_print(sh, "  CLKIN_LOS: %s", clkinLos ? "1 (LOSS OF SIGNAL)" : "0 (40 MHz TCXO Present)");
  shell_print(sh, "  REV_ID:    %u", revId);

  uint8_t reg3 = 0u;
  if (Si5351Driver::readRegister(3u, reg3) == 0) {
    shell_print(sh, "  Reg 3 OEB: 0x%02X (enabled mask ~Reg3 = 0x%02X, swMask = 0x%02X)",
                reg3, static_cast<unsigned int>(~reg3 & 0xFFu),
                static_cast<unsigned int>(Si5351Driver::getChannelEnabledMask()));
  }
  shell_print(sh, "  OE_SW:     %d | OEB_GPIO: %d",
              Si5351Driver::isOutputEnabled() ? 1 : 0,
              Si5351Driver::isOEPinAsserted() ? 1 : 0);
  return 0;
}

int cmdSi5351Read(const struct shell* sh, size_t argc, char** argv) {
  if (argc < 2) {
    shell_error(sh, "Usage: si5351 read <reg: dec/hex>");
    return -EINVAL;
  }
  uint8_t reg = static_cast<uint8_t>(strtoul(argv[1], NULL, 0));
  uint8_t val = 0;
  int ret = Si5351Driver::readRegister(reg, val);
  if (ret != 0) {
    shell_error(sh, "Failed to read Si5351 register %u: err %d", reg, ret);
    return ret;
  }
  shell_print(sh, "Si5351 Reg[%u / 0x%02X] = 0x%02X (%u)", reg, reg, val, val);
  return 0;
}

int cmdSi5351Write(const struct shell* sh, size_t argc, char** argv) {
  if (argc < 3) {
    shell_error(sh, "Usage: si5351 write <reg: dec/hex> <val: dec/hex>");
    return -EINVAL;
  }
  uint8_t reg = static_cast<uint8_t>(strtoul(argv[1], NULL, 0));
  uint8_t val = static_cast<uint8_t>(strtoul(argv[2], NULL, 0));
  int ret = Si5351Driver::writeRegister(reg, val);
  if (ret != 0) {
    shell_error(sh, "Failed to write Si5351 register %u: err %d", reg, ret);
    return ret;
  }
  shell_print(sh, "Wrote 0x%02X to Si5351 Reg[%u / 0x%02X]", val, reg, reg);
  return 0;
}

int cmdSi5351Tune(const struct shell* sh, size_t argc, char** argv) {
  if (argc < 2) {
    shell_error(sh, "Usage: si5351 tune <freqHz> [offsetHz: default 12000] [mode: 4|8]");
    return -EINVAL;
  }
  uint32_t freqHz = static_cast<uint32_t>(strtoul(argv[1], NULL, 0));
  uint32_t offsetHz = 12000;
  if (argc >= 3) {
    offsetHz = static_cast<uint32_t>(strtoul(argv[2], NULL, 0));
  }
  bool isFourPhase = (freqHz >= 15000000U);
  if (argc >= 4) {
    int m = atoi(argv[3]);
    isFourPhase = (m == 4);
  }

  int ret = Si5351Driver::setVFOFrequency(freqHz, offsetHz, isFourPhase);
  if (ret == 0) {
    shell_print(sh, "Si5351 tuned to %u Hz (IF offset: %u Hz, Mode: %s)",
                freqHz, offsetHz, isFourPhase ? "4-Phase" : "8-Phase");
  } else {
    shell_error(sh, "Si5351 tune failed (%d)!", ret);
  }
  return ret;
}

int cmdSi5351OE(const struct shell* sh, size_t argc, char** argv) {
  if (argc < 2) {
    shell_error(sh, "Usage: si5351 oe <0|1>");
    return -EINVAL;
  }
  bool enable = (atoi(argv[1]) != 0);
  Si5351Driver::outputEnable(enable);
  shell_print(sh, "Si5351 Outputs %s", enable ? "Enabled" : "Disabled");
  return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(si5351SubCmds,
  SHELL_CMD_ARG(status, NULL, "Show Si5351 PLL lock and reference status", cmdSi5351Status, 1, 0),
  SHELL_CMD_ARG(read,   NULL, "Read Si5351 register: si5351 read <reg>",   cmdSi5351Read,   2, 0),
  SHELL_CMD_ARG(write,  NULL, "Write Si5351 register: si5351 write <reg> <val>", cmdSi5351Write, 3, 0),
  SHELL_CMD_ARG(tune,   NULL, "Tune VFO: si5351 tune <freqHz> [offsetHz] [4|8]", cmdSi5351Tune,  2, 2),
  SHELL_CMD_ARG(oe,     NULL, "Enable/disable outputs: si5351 oe <0|1>",   cmdSi5351OE,     2, 0),
  SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(si5351, &si5351SubCmds, "NexRx Si5351 Synthesizer Commands", NULL);

/* =========================================================================
 * LED Manager Shell Commands
 * ========================================================================= */

int cmdLEDStage(const struct shell* sh, size_t argc, char** argv) {
  if (argc < 2) {
    shell_print(sh, "Current stage: %s", LEDManager::instance().getCurrentStageName());
    shell_print(sh, "Available stages: poweron, cpld, si5351, usb, ready");
    return 0;
  }

  const char* stageStr = argv[1];
  if (strcmp(stageStr, "poweron") == 0) {
    LEDManager::instance().onPowerOn();
  } else if (strcmp(stageStr, "cpld") == 0) {
    LEDManager::instance().onCPLDConfig();
  } else if (strcmp(stageStr, "si5351") == 0) {
    LEDManager::instance().onSi5351Setup();
  } else if (strcmp(stageStr, "usb") == 0) {
    LEDManager::instance().onUSBConfig();
  } else if (strcmp(stageStr, "ready") == 0) {
    LEDManager::instance().onReady();
  } else {
    shell_error(sh, "Unknown stage '%s'. Use: poweron, cpld, si5351, usb, ready", stageStr);
    return -EINVAL;
  }
  shell_print(sh, "LED Stage set to %s", LEDManager::instance().getCurrentStageName());
  return 0;
}

int cmdLEDRGB(const struct shell* sh, size_t argc, char** argv) {
  if (argc < 4) {
    shell_error(sh, "Usage: led rgb <r: 0-255> <g: 0-255> <b: 0-255>");
    return -EINVAL;
  }
  uint8_t r = static_cast<uint8_t>(atoi(argv[1]));
  uint8_t g = static_cast<uint8_t>(atoi(argv[2]));
  uint8_t b = static_cast<uint8_t>(atoi(argv[3]));
  LEDManager::instance().setColor(r, g, b);
  shell_print(sh, "LED Breathing RGB hue set to (%u, %u, %u)", r, g, b);
  return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(ledSubCmds,
  SHELL_CMD_ARG(stage, NULL, "Get or set boot stage: led stage [poweron|cpld|si5351|usb|ready]", cmdLEDStage, 1, 1),
  SHELL_CMD_ARG(rgb,   NULL, "Set custom breathing RGB hue: led rgb <r> <g> <b>",                 cmdLEDRGB,   4, 0),
  SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(led, &ledSubCmds, "NexRx Status LED Breather Commands", NULL);

/* =========================================================================
 * ADC / OSD / USB / Front-End Diagnostic Commands
 * ========================================================================= */

int cmdADCStatus(const struct shell* sh, size_t argc, char** argv) {
  ARG_UNUSED(argc);
  ARG_UNUSED(argv);
  shell_print(sh, "ADC Ready Mask: 0x%02X | PGA Gain: %u dB",
              TLV320ADC5140::getReadyMask(), TLV320ADC5140::getPGAGain());
  for (int dev = 0; dev < TLV320ADC5140::NUM_DEVICES; ++dev) {
    uint8_t sleepCfg = 0;
    uint8_t asiCfg0 = 0;
    uint8_t pwrCfg = 0;
    uint8_t asiSts = 0;
    uint8_t devSts0 = 0;
    uint8_t devSts1 = 0;
    bool ok = TLV320ADC5140::verifyCommunication(dev, &sleepCfg, &asiCfg0, &pwrCfg);
    TLV320ADC5140::readStatus(dev, &asiSts, &devSts0, &devSts1);
    shell_print(sh,
                "  ADC[%d]: %s SLEEP_CFG=0x%02X ASI_CFG0=0x%02X PWR_CFG=0x%02X ASI_STS=0x%02X DEV0=0x%02X DEV1=0x%02X",
                dev, ok ? "OK" : "ERR", sleepCfg, asiCfg0, pwrCfg, asiSts, devSts0, devSts1);
  }
  return 0;
}

int cmdADCRead(const struct shell* sh, size_t argc, char** argv) {
  if (argc < 3) {
    shell_error(sh, "Usage: adc read <0|1> <reg>");
    return -EINVAL;
  }
  int dev = atoi(argv[1]);
  uint8_t reg = static_cast<uint8_t>(strtoul(argv[2], nullptr, 0));
  uint8_t val = 0;
  if (!TLV320ADC5140::readRegister(dev, reg, &val)) {
    shell_error(sh, "ADC[%d] read failed at 0x%02X", dev, reg);
    return -EIO;
  }
  shell_print(sh, "ADC[%d] Reg[0x%02X] = 0x%02X (%u)", dev, reg, val, val);
  return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(adcSubCmds,
  SHELL_CMD_ARG(status, NULL, "Read TLV320ADC5140 status registers", cmdADCStatus, 1, 0),
  SHELL_CMD_ARG(read,   NULL, "Read ADC register: adc read <0|1> <reg>", cmdADCRead, 3, 0),
  SHELL_SUBCMD_SET_END
);
SHELL_CMD_REGISTER(adc, &adcSubCmds, "TLV320ADC5140 Diagnostics", NULL);

int cmdOSDStatus(const struct shell* sh, size_t argc, char** argv) {
  ARG_UNUSED(argc);
  ARG_UNUSED(argv);
  OSDCapture::CaptureStats s = OSDCapture::getStats();
  const char* selStr = (s.osdSelect == 1u) ? "osd0" : ((s.osdSelect == 2u) ? "osd1" : "both");
  shell_print(sh, "OSD Capture: streaming=%s sel=%s seq=%u dmaHalves=%u overruns=%u",
              s.streaming ? "YES" : "NO", selStr, s.sequence, s.dmaHalfCount, s.overruns);
  shell_print(sh, "  USB TX: ok=%u err=%u | Peak=%d | Raw0=0x%08X Raw1=0x%08X",
              s.usbTxOk, s.usbTxErr, s.lastPeak, s.rawWord0, s.rawWord1);
  shell_print(sh, "  SAI2_B: CR1=0x%08X SR=0x%08X | SAI2_A: CR1=0x%08X SR=0x%08X",
              s.sai2BCr1, s.sai2BSr, s.sai2ACr1, s.sai2ASr);
  shell_print(sh, "  DSP Lock: ClkErr=%+.2f ppm | Phase=%+.1f deg | Coh=%.2f",
              static_cast<double>(s.clockErrPpm),
              static_cast<double>(s.phaseAlignDeg),
              static_cast<double>(s.phaseCoherence));
  return 0;
}

int cmdOSDSelect(const struct shell* sh, size_t argc, char** argv) {
  if (argc < 2) {
    shell_error(sh, "Usage: osd select <both|0|1>");
    return -EINVAL;
  }
  const char* arg = argv[1];
  OSDCapture::OSDSelect sel = OSDCapture::OSDSelect::both;
  if (strcmp(arg, "both") == 0) {
    sel = OSDCapture::OSDSelect::both;
  } else if (strcmp(arg, "0") == 0 || strcmp(arg, "osd0") == 0) {
    sel = OSDCapture::OSDSelect::osd0;
  } else if (strcmp(arg, "1") == 0 || strcmp(arg, "osd1") == 0) {
    sel = OSDCapture::OSDSelect::osd1;
  } else {
    shell_error(sh, "Invalid OSD selector '%s' (expected both, 0, or 1)", arg);
    return -EINVAL;
  }
  OSDCapture::setOSDSelect(sel);
  shell_print(sh, "OSD selector set to %s",
              (sel == OSDCapture::OSDSelect::osd0) ? "osd0" :
              ((sel == OSDCapture::OSDSelect::osd1) ? "osd1" : "both"));
  return 0;
}

int cmdOSDStart(const struct shell* sh, size_t argc, char** argv) {
  ARG_UNUSED(argc);
  ARG_UNUSED(argv);
  OSDCapture::start();
  shell_print(sh, "OSD capture stream started");
  return 0;
}

int cmdOSDStop(const struct shell* sh, size_t argc, char** argv) {
  ARG_UNUSED(argc);
  ARG_UNUSED(argv);
  OSDCapture::stop();
  shell_print(sh, "OSD capture stream stopped");
  return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(osdSubCmds,
  SHELL_CMD_ARG(status, NULL, "Show SAI2/DMA/DSP capture stats", cmdOSDStatus, 1, 0),
  SHELL_CMD_ARG(start,  NULL, "Start OSD capture stream", cmdOSDStart, 1, 0),
  SHELL_CMD_ARG(stop,   NULL, "Stop OSD capture stream", cmdOSDStop, 1, 0),
  SHELL_CMD_ARG(select, NULL, "Select OSD source: osd select <both|0|1>", cmdOSDSelect, 2, 0),
  SHELL_SUBCMD_SET_END
);
SHELL_CMD_REGISTER(osd, &osdSubCmds, "OSD SAI2/DMA Capture Commands", NULL);

int cmdUSBStatus(const struct shell* sh, size_t argc, char** argv) {
  ARG_UNUSED(argc);
  ARG_UNUSED(argv);
  USBManager::USBStats u = USBManager::getStats();
  shell_print(sh, "USB Vendor Class: configured=%s IF=%u EPs(StreamIN=0x%02X CtrlOUT=0x%02X CtrlIN=0x%02X)",
              u.hostConfigured ? "YES" : "NO", u.vendorIf, u.epStreamIn, u.epCtrlOut, u.epCtrlIn);
  shell_print(sh, "  Stream TX: ok=%u err=%u | Ctrl RX=%u TX=%u err=%u crcErr=%u resync=%u",
              u.streamTxOk, u.streamTxErr, u.ctrlRxPackets, u.ctrlTxPackets, u.ctrlTxErr,
              u.ctrlCrcErrors, u.ctrlResyncs);
  return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(usbSubCmds,
  SHELL_CMD_ARG(status, NULL, "Show USB Vendor Bulk stats", cmdUSBStatus, 1, 0),
  SHELL_SUBCMD_SET_END
);
SHELL_CMD_REGISTER(usb, &usbSubCmds, "USB Vendor Interface Diagnostics", NULL);

int cmdFEStatus(const struct shell* sh, size_t argc, char** argv) {
  ARG_UNUSED(argc);
  ARG_UNUSED(argv);
  shell_print(sh, "Front-End: Atten=%d dB | BPF=%d | HPF=%s",
              FrontEndDriver::getAttenuation(),
              FrontEndDriver::getBpfIndex(),
              FrontEndDriver::isHpfBypassed() ? "BYPASS" : "ENABLED");
  return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(feSubCmds,
  SHELL_CMD_ARG(status, NULL, "Show attenuator, BPF, and HPF state", cmdFEStatus, 1, 0),
  SHELL_SUBCMD_SET_END
);
SHELL_CMD_REGISTER(fe, &feSubCmds, "RF Front-End Diagnostics", NULL);

} // namespace

} // namespace nexrx
