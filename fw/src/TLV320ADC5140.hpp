#pragma once

#include <zephyr/kernel.h>
#include <stdint.h>

namespace nexrx {

class TLV320ADC5140 {
public:
  static constexpr int NUM_DEVICES = 2; // OSD0 (slave 0) and OSD1 (slave 1)
  static constexpr int CHANNELS_PER_DEV = 4;
  static constexpr uint8_t MAX_GAIN_DB = 42;

  // Registers on Page 0
  static constexpr uint8_t REG_PAGE_SELECT = 0x00;
  static constexpr uint8_t REG_SW_RESET = 0x01;
  static constexpr uint8_t REG_SLEEP_CFG = 0x02;
  static constexpr uint8_t REG_ASI_CFG0 = 0x07;
  static constexpr uint8_t REG_ASI_CH1 = 0x0B;
  static constexpr uint8_t REG_ASI_CH2 = 0x0C;
  static constexpr uint8_t REG_ASI_CH3 = 0x0D;
  static constexpr uint8_t REG_ASI_CH4 = 0x0E;
  static constexpr uint8_t REG_ASI_STS = 0x15;
  static constexpr uint8_t REG_CH1_CFG0 = 0x3C;
  static constexpr uint8_t REG_CH1_CFG1 = 0x3D;
  static constexpr uint8_t REG_CH2_CFG0 = 0x41;
  static constexpr uint8_t REG_CH2_CFG1 = 0x42;
  static constexpr uint8_t REG_CH3_CFG0 = 0x46;
  static constexpr uint8_t REG_CH3_CFG1 = 0x47;
  static constexpr uint8_t REG_CH4_CFG0 = 0x4B;
  static constexpr uint8_t REG_CH4_CFG1 = 0x4C;
  static constexpr uint8_t REG_DSP_CFG0 = 0x6B;
  static constexpr uint8_t REG_IN_CH_EN = 0x73;
  static constexpr uint8_t REG_ASI_OUT_CH_EN = 0x74;
  static constexpr uint8_t REG_PWR_CFG = 0x75;
  static constexpr uint8_t REG_DEV_STS0 = 0x76;
  static constexpr uint8_t REG_DEV_STS1 = 0x77;

  static void init();
  static void reset();

  /**
   * @brief Sets the PGA gain for a specific channel on a device.
   * @param devIndex Device index (0 for OSD0, 1 for OSD1).
   * @param channel Channel index (0 to 3).
   * @param gainDB Analog PGA gain in dB (0 to 42 dB).
   * @return true on success, false on error.
   */
  static bool setChannelGain(int devIndex, int channel, uint8_t gainDB);

  /**
   * @brief Sets the PGA gain for all channels on a single ADC device.
   * @param devIndex Device index (0 for OSD0, 1 for OSD1).
   * @param gainDB Analog PGA gain in dB (0 to 42 dB).
   * @return true on success, false on error.
   */
  static bool setDevicePGAGain(int devIndex, uint8_t gainDB);

  /**
   * @brief Updates the cached PGA gain value after per-device hardware writes succeed.
   * @param gainDB Analog PGA gain in dB (0 to 42 dB).
   */
  static void updateCachedPGAGain(uint8_t gainDB);

  /**
   * @brief Sets the PGA gain for all channels across both OSD ADCs.
   * @param gainDB Analog PGA gain in dB (0 to 42 dB).
   * @return true on success, false on error.
   */
  static bool setPGAGain(uint8_t gainDB);

  static uint8_t getPGAGain();
  static uint8_t getReadyMask();
  static bool verifyCommunication(int devIndex,
                                  uint8_t* sleepCfgOut = nullptr,
                                  uint8_t* asiCfg0Out = nullptr,
                                  uint8_t* pwrCfgOut = nullptr);
  static bool readStatus(int devIndex,
                         uint8_t* asiStsOut,
                         uint8_t* devSts0Out = nullptr,
                         uint8_t* devSts1Out = nullptr);

  /**
   * @brief Writes a register on the specified device.
   */
  static bool writeRegister(int devIndex, uint8_t reg, uint8_t value);

  /**
   * @brief Reads a register from the specified device.
   */
  static bool readRegister(int devIndex, uint8_t reg, uint8_t* value);

private:
  static uint8_t currentGainDB;
  static uint8_t readyMask;
};

} // namespace nexrx
