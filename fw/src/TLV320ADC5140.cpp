#include "TLV320ADC5140.hpp"
#include <zephyr/device.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <algorithm>

LOG_MODULE_REGISTER(TLV320ADC5140, LOG_LEVEL_INF);

namespace nexrx {

namespace {

const struct gpio_dt_spec adcResetGpio = GPIO_DT_SPEC_GET_OR(DT_NODELABEL(adc_reset), gpios, {0});

struct spi_dt_spec makeAdcSpiSpec(uint16_t slaveIdx, const struct gpio_dt_spec& csGpio) {
  struct spi_dt_spec spec = {};
  spec.bus = DEVICE_DT_GET(DT_ALIAS(osd_spi));
  spec.config.frequency = 10000000u;
  spec.config.operation = SPI_OP_MODE_MASTER | SPI_TRANSFER_MSB | SPI_WORD_SET(8) | SPI_MODE_CPHA;
  spec.config.slave = slaveIdx;
  spec.config.cs.gpio = csGpio;
  spec.config.cs.delay = 0u;
  spec.config.cs.cs_is_gpio = true;
  return spec;
}

const struct spi_dt_spec adcSpiSpecs[TLV320ADC5140::NUM_DEVICES] = {
  makeAdcSpiSpec(0u, SPI_CS_GPIOS_DT_SPEC_GET(DT_NODELABEL(osd0_adc))),
  makeAdcSpiSpec(1u, SPI_CS_GPIOS_DT_SPEC_GET(DT_NODELABEL(osd1_adc))),
};

// SLEEP_CFG (0x02): Bit 7 = AREG_SELECT (1 = internal 1.8V AREG), Bit 0 = SLEEP_ENZ (1 = active)
constexpr uint8_t sleepCfgActiveInternalAreg = (1u << 7) | (1u << 0);

// ASI_CFG0 (0x07): Bits[7:6] = 00 (TDM), Bits[5:4] = 11 (32-bit slot length for 24-bit data)
constexpr uint8_t asiCfg0Tdm32Bit = (0u << 6) | (3u << 4);

// CHx_CFG0 (0x3C/0x41/0x46/0x4B): Differential line input, AC-coupled, 20 kOhm impedance
// Bits[7:6] = 00 (Diff), Bit[5:4] = 00 (Line), Bit[3:2] = 10 (20 kOhm), Bit[1] = 0 (AC coupled)
constexpr uint8_t chCfg0DiffLine20k = (2u << 2);

// DSP_CFG0 (0x6B): Bits[5:4] = 00 (Linear phase decimation), Bits[1:0] = 01 (HPF 0.00025*fs = 24 Hz DC block)
constexpr uint8_t dspCfg0LinearPhaseHpf = (0u << 4) | 0x01u;

// IN_CH_EN (0x73) & ASI_OUT_CH_EN (0x74): Enable channels 1..4 (bits 7:4)
constexpr uint8_t ch1To4EnableMask = 0xF0u;

// PWR_CFG (0x75): Bits[7:5] = ADC_PDZ | PLL_PDZ | MICBIAS_PDZ (power up ADC + PLL)
constexpr uint8_t pwrCfgAdcPllOn = (1u << 7) | (1u << 6) | (1u << 5);

} // namespace

uint8_t TLV320ADC5140::currentGainDB = 0;
uint8_t TLV320ADC5140::readyMask = 0;

void TLV320ADC5140::init() {
  for (int dev = 0; dev < NUM_DEVICES; dev++) {
    if (!spi_is_ready_dt(&adcSpiSpecs[dev])) {
      LOG_ERR("TLV320ADC5140: SPI bus/CS not ready for device %d", dev);
      return;
    }
  }

  readyMask = 0;
  reset();

  for (int dev = 0; dev < NUM_DEVICES; dev++) {
    // Select Page 0
    writeRegister(dev, REG_PAGE_SELECT, 0x00);

    // Software reset
    writeRegister(dev, REG_SW_RESET, 0x01);
    k_sleep(K_MSEC(10));

    // Wake device from sleep and enable internal 1.8V AREG
    writeRegister(dev, REG_SLEEP_CFG, sleepCfgActiveInternalAreg);
    k_sleep(K_MSEC(10));

    // ASI configuration: TDM format, 32-bit slot length (4 channels x 32 bits = 128 BCLKs/frame)
    writeRegister(dev, REG_ASI_CFG0, asiCfg0Tdm32Bit);

    // Assign channels 1..4 to TDM slots 0..3
    writeRegister(dev, REG_ASI_CH1, 0x00);
    writeRegister(dev, REG_ASI_CH2, 0x01);
    writeRegister(dev, REG_ASI_CH3, 0x02);
    writeRegister(dev, REG_ASI_CH4, 0x03);

    // Configure differential AC-coupled 20 kOhm inputs
    writeRegister(dev, REG_CH1_CFG0, chCfg0DiffLine20k);
    writeRegister(dev, REG_CH2_CFG0, chCfg0DiffLine20k);
    writeRegister(dev, REG_CH3_CFG0, chCfg0DiffLine20k);
    writeRegister(dev, REG_CH4_CFG0, chCfg0DiffLine20k);

    // Linear-phase decimation filter with 24 Hz (0.00025 * fs) DC-blocking HPF for 96 ksps TDM output
    writeRegister(dev, REG_DSP_CFG0, dspCfg0LinearPhaseHpf);

    // Default PGA gain to 0 dB
    for (int ch = 0; ch < CHANNELS_PER_DEV; ch++) {
      setChannelGain(dev, ch, 0);
    }

    // Enable input channels 1-4
    writeRegister(dev, REG_IN_CH_EN, ch1To4EnableMask);

    // Enable ASI output channels 1-4
    writeRegister(dev, REG_ASI_OUT_CH_EN, ch1To4EnableMask);

    // Power up ADC cores and PLL
    writeRegister(dev, REG_PWR_CFG, pwrCfgAdcPllOn);

    uint8_t sleepCfg = 0;
    uint8_t asiCfg0 = 0;
    uint8_t pwrCfg = 0;
    if (verifyCommunication(dev, &sleepCfg, &asiCfg0, &pwrCfg)) {
      readyMask |= static_cast<uint8_t>(1u << dev);
      LOG_INF("TLV320ADC5140: Dev %d verified (SLEEP=0x%02X ASI=0x%02X PWR=0x%02X)",
              dev, sleepCfg, asiCfg0, pwrCfg);
    } else {
      LOG_ERR("TLV320ADC5140: Dev %d readback mismatch (SLEEP=0x%02X ASI=0x%02X PWR=0x%02X)",
              dev, sleepCfg, asiCfg0, pwrCfg);
    }
  }
  currentGainDB = 0;
}

void TLV320ADC5140::reset() {
  if (device_is_ready(adcResetGpio.port)) {
    gpio_pin_configure_dt(&adcResetGpio, GPIO_OUTPUT_ACTIVE);
    gpio_pin_set_dt(&adcResetGpio, 1);
    k_sleep(K_MSEC(5));
    gpio_pin_set_dt(&adcResetGpio, 0);
    k_sleep(K_MSEC(10));
    LOG_INF("TLV320ADC5140: Hardware reset pulse complete");
  }
}

bool TLV320ADC5140::setChannelGain(int devIndex, int channel, uint8_t gainDB) {
  if (devIndex < 0 || devIndex >= NUM_DEVICES) {
    return false;
  }
  if (channel < 0 || channel >= CHANNELS_PER_DEV) {
    return false;
  }

  if (gainDB > MAX_GAIN_DB) {
    gainDB = MAX_GAIN_DB;
  }

  constexpr uint8_t chRegs[CHANNELS_PER_DEV] = {
    REG_CH1_CFG1,
    REG_CH2_CFG1,
    REG_CH3_CFG1,
    REG_CH4_CFG1
  };

  // Bits 7:2 configure analog PGA gain (0 to 42 dB in 1 dB steps)
  uint8_t regVal = static_cast<uint8_t>((gainDB & 0x3F) << 2);
  return writeRegister(devIndex, chRegs[channel], regVal);
}

bool TLV320ADC5140::setDevicePGAGain(int devIndex, uint8_t gainDB) {
  if (devIndex < 0 || devIndex >= NUM_DEVICES) {
    return false;
  }
  if (gainDB > MAX_GAIN_DB) {
    gainDB = MAX_GAIN_DB;
  }
  bool allOk = true;
  for (int ch = 0; ch < CHANNELS_PER_DEV; ch++) {
    if (!setChannelGain(devIndex, ch, gainDB)) {
      allOk = false;
    }
  }
  return allOk;
}

void TLV320ADC5140::updateCachedPGAGain(uint8_t gainDB) {
  if (gainDB > MAX_GAIN_DB) {
    gainDB = MAX_GAIN_DB;
  }
  currentGainDB = gainDB;
  LOG_DBG("TLV320ADC5140: Set all PGA gains to %u dB", gainDB);
}

bool TLV320ADC5140::setPGAGain(uint8_t gainDB) {
  if (gainDB > MAX_GAIN_DB) {
    gainDB = MAX_GAIN_DB;
  }
  bool allOk = true;
  for (int dev = 0; dev < NUM_DEVICES; dev++) {
    if (!setDevicePGAGain(dev, gainDB)) {
      allOk = false;
    }
  }
  if (allOk) {
    updateCachedPGAGain(gainDB);
  }
  return allOk;
}

uint8_t TLV320ADC5140::getPGAGain() {
  return currentGainDB;
}

uint8_t TLV320ADC5140::getReadyMask() {
  return readyMask;
}

bool TLV320ADC5140::verifyCommunication(int devIndex,
                                        uint8_t* sleepCfgOut,
                                        uint8_t* asiCfg0Out,
                                        uint8_t* pwrCfgOut) {
  if (devIndex < 0 || devIndex >= NUM_DEVICES) {
    return false;
  }
  uint8_t sleepVal = 0;
  uint8_t asiVal = 0;
  uint8_t pwrVal = 0;
  bool ok = readRegister(devIndex, REG_SLEEP_CFG, &sleepVal) &&
            readRegister(devIndex, REG_ASI_CFG0, &asiVal) &&
            readRegister(devIndex, REG_PWR_CFG, &pwrVal);
  if (sleepCfgOut != nullptr) {
    *sleepCfgOut = sleepVal;
  }
  if (asiCfg0Out != nullptr) {
    *asiCfg0Out = asiVal;
  }
  if (pwrCfgOut != nullptr) {
    *pwrCfgOut = pwrVal;
  }
  return ok && (sleepVal == sleepCfgActiveInternalAreg);
}

bool TLV320ADC5140::readStatus(int devIndex,
                               uint8_t* asiStsOut,
                               uint8_t* devSts0Out,
                               uint8_t* devSts1Out) {
  if (devIndex < 0 || devIndex >= NUM_DEVICES) {
    return false;
  }
  uint8_t asiSts = 0;
  uint8_t devSts0 = 0;
  uint8_t devSts1 = 0;
  bool ok = readRegister(devIndex, REG_ASI_STS, &asiSts) &&
            readRegister(devIndex, REG_DEV_STS0, &devSts0) &&
            readRegister(devIndex, REG_DEV_STS1, &devSts1);
  if (asiStsOut != nullptr) {
    *asiStsOut = asiSts;
  }
  if (devSts0Out != nullptr) {
    *devSts0Out = devSts0;
  }
  if (devSts1Out != nullptr) {
    *devSts1Out = devSts1;
  }
  return ok;
}

bool TLV320ADC5140::writeRegister(int devIndex, uint8_t reg, uint8_t value) {
  if (devIndex < 0 || devIndex >= NUM_DEVICES || !spi_is_ready_dt(&adcSpiSpecs[devIndex])) {
    return false;
  }

  // Byte 0: Register address shifted left by 1 with R/W bit 0 (Write)
  // Byte 1: Value to write
  uint8_t tx[2] = {
    static_cast<uint8_t>((reg << 1) & 0xFE),
    value
  };

  struct spi_buf txBuf = { .buf = tx, .len = 2 };
  struct spi_buf_set txBufs = { .buffers = &txBuf, .count = 1 };

  return (spi_write_dt(&adcSpiSpecs[devIndex], &txBufs) == 0);
}

bool TLV320ADC5140::readRegister(int devIndex, uint8_t reg, uint8_t* value) {
  if (value == nullptr || devIndex < 0 || devIndex >= NUM_DEVICES || !spi_is_ready_dt(&adcSpiSpecs[devIndex])) {
    return false;
  }

  // Byte 0: Register address shifted left by 1 with R/W bit 1 (Read)
  // Byte 1: Dummy clock byte
  uint8_t tx[2] = {
    static_cast<uint8_t>((reg << 1) | 0x01),
    0x00
  };
  uint8_t rx[2] = { 0, 0 };

  struct spi_buf txBuf = { .buf = tx, .len = 2 };
  struct spi_buf_set txBufs = { .buffers = &txBuf, .count = 1 };
  struct spi_buf rxBuf = { .buf = rx, .len = 2 };
  struct spi_buf_set rxBufs = { .buffers = &rxBuf, .count = 1 };

  if (spi_transceive_dt(&adcSpiSpecs[devIndex], &txBufs, &rxBufs) == 0) {
    *value = rx[1];
    return true;
  }

  return false;
}

} // namespace nexrx
