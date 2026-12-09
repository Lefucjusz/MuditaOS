// Copyright (c) 2017-2023, Mudita Sp. z.o.o. All rights reserved.
// For licensing, see https://github.com/mudita/MuditaOS/LICENSE.md

#include "battery_charger.hpp"
#include "battery_charger_utils.hpp"
#include "FuelGaugeConfig.hpp"

#include <fsl_common.h>
#include <FreeRTOS.h>
#include <task.h>

#include <board/BoardDefinitions.hpp>
#include <drivers/gpio/DriverGPIO.hpp>
#include <drivers/i2c/DriverI2C.hpp>

#include <map>
#include <log/log.hpp>
#include <magic_enum.hpp>

namespace bsp::battery_charger
{
    namespace
    {
        constexpr std::uint32_t i2cSubaddressSize{1};

        constexpr std::uint8_t VSYS_MIN{0x80}; // 3.6V

        constexpr units::SOC fullyChargedSOC{100};
        constexpr units::SOC dischargingSocDelta{5};
        constexpr units::SOC chargingSocDelta{1};
        constexpr units::SOC maxSocPercentageError{20};

        constexpr std::uint16_t maxVoltagemV{4400};
        constexpr std::uint16_t minVoltagemV{3600};

        constexpr auto currentSenseGain{0.15625f};  // mA
        constexpr auto voltageSenseGain{0.078125f}; // mV

        constexpr std::uint16_t maxMinMilliVoltGain{20};

        // NTC calibration values
        constexpr std::uint16_t temperatureConversionGain{0xEE56};
        constexpr std::uint16_t temperatureConversionOffset{0x1DA4};

        // Time for charger to settle down after setting configuration
        constexpr auto chargerSyncTimeMs{100};

        namespace fuel_gauge_params
        {
            /// Parameters calculated in in MAXIM EVKIT software
            /// Initial parameters for fuel gauge battery model
            constexpr std::uint16_t LearnCFG{0x2602};
            constexpr std::uint16_t FilterCFG{0xCEA0}; // Current filter Tc = 0.7s
            constexpr std::uint16_t MiscCFG{0x01D0};
            constexpr std::uint16_t RelaxCFG{0x2039};
            constexpr std::uint16_t RCOMP0{0x0070};
            constexpr std::uint16_t TempCo{0x263D};
            constexpr std::uint16_t QResidual00{0x2280};
            constexpr std::uint16_t QResidual10{0x1000};
            constexpr std::uint16_t QResidual20{0x0681};
            constexpr std::uint16_t QResidual30{0x0682};
            /// 1600mAh initial battery capacity
            constexpr std::uint16_t FullCAPNom{0x0C80};
            constexpr std::uint16_t FullCAPRep{0x0C80};
            constexpr std::uint16_t DesignCap{0x0C80};
            constexpr std::uint16_t dQacc{0x00C8};
            constexpr std::uint16_t dPacc{0x0C80};
            /// Charge termination current = 125mA
            constexpr std::uint16_t ICHGTerm{0x0320};
            /// Empty battery = 3V
            constexpr std::uint16_t V_empty{0x965A};
            /// Fully charged threshold = 90%
            constexpr std::uint16_t FullSOCthr{0x5A00};
        } // namespace fuel_gauge_params

        struct TemperatureThresholds
        {
            int lowTemperatureThreshold;
            int highTemperatureThreshold;
            std::uint8_t alertLow;
            std::uint8_t alertHigh;
        };

        class RawSocValue
        {
          public:
            bool update(const units::SOC newSoc)
            {
                last    = current;
                current = newSoc;
                return current == last;
            }

          private:
            units::SOC current{};
            units::SOC last{};
        };

        RawSocValue rawSoc{};
        FuelGaugeConfig fuelGaugeConfig{};
        std::optional<CHG_DETAILS_01> lastChargerDetails{};

        constexpr std::uint8_t maxAlertDisabled{0x7F};
        constexpr std::uint8_t minAlertDisabled{0x80};

        // INT is triggered if T >= maxThreshold || T < minThreshold
        constexpr std::uint8_t lowHysteresis{1};
        constexpr std::uint8_t highHysteresis{2};

        const std::map<TemperatureRanges, TemperatureThresholds> temperatureRanges{
            {TemperatureRanges::Cold, {std::numeric_limits<std::int8_t>::min(), 1, minAlertDisabled, 1}},
            {TemperatureRanges::Cdeg1to15, {1, 15, 0, 15 + highHysteresis}},
            {TemperatureRanges::Cdeg15to30, {15, 30, 15 - lowHysteresis, 30 + highHysteresis}},
            {TemperatureRanges::Cdeg30to35, {30, 35, 30 - lowHysteresis, 35 + highHysteresis}},
            {TemperatureRanges::Cdeg35to45, {35, 45, 35 - lowHysteresis, 45 + highHysteresis}},
            {TemperatureRanges::Hot, {45, std::numeric_limits<std::int8_t>::max(), 45, maxAlertDisabled}}};

        std::shared_ptr<drivers::DriverI2C> i2c;
        std::shared_ptr<drivers::DriverGPIO> chargerGpio;
        std::shared_ptr<drivers::DriverGPIO> protectorGpio;

        drivers::I2CAddress fuelGaugeAddress      = {FUEL_GAUGE_I2C_ADDR, 0, i2cSubaddressSize};
        drivers::I2CAddress batteryChargerAddress = {BATTERY_CHARGER_I2C_ADDR, 0, i2cSubaddressSize};
        drivers::I2CAddress topControllerAddress  = {TOP_CONTROLLER_I2C_ADDR, 0, i2cSubaddressSize};

        inline constexpr bool isChargerInputValid(std::uint8_t chargerStatus)
        {
            return static_cast<bool>(chargerStatus & static_cast<std::uint8_t>(CHG_INT::CHGIN_I));
        }

        inline constexpr units::SOC getBatteryLevelFromRegisterValue(const Register registerValue)
        {
            /// 16 bit result. The high byte indicates 1% per LSB. The low byte reports fractional percent. We don't
            /// care about fractional part.
            return (registerValue & 0xFF00) >> 8;
        }

        inline bool isSocDataDiscrepancy(units::SOC SoC1, units::SOC SoC2)
        {
            return (std::abs(SoC1 - SoC2) > maxSocPercentageError);
        }

        int fuelGaugeWrite(Registers registerAddress, std::uint16_t value)
        {
            fuelGaugeAddress.subAddress = static_cast<std::uint32_t>(registerAddress);
            const auto ret = i2c->Write(fuelGaugeAddress, reinterpret_cast<std::uint8_t *>(&value), sizeof(value));

            if (ret != sizeof(value)) {
                return kStatus_Fail;
            }
            return kStatus_Success;
        }

        std::pair<int, std::uint16_t> fuelGaugeRead(Registers registerAddress)
        {
            std::uint16_t value;
            auto status                 = kStatus_Success;
            fuelGaugeAddress.subAddress = static_cast<std::uint32_t>(registerAddress);
            const auto ret = i2c->Read(fuelGaugeAddress, reinterpret_cast<std::uint8_t *>(&value), sizeof(value));

            if (ret != sizeof(value)) {
                status = kStatus_Fail;
            }
            return {status, value};
        }

        int chargerWrite(Registers registerAddress, std::uint8_t value)
        {
            batteryChargerAddress.subAddress = static_cast<std::uint32_t>(registerAddress);
            const auto ret                   = i2c->Write(batteryChargerAddress, &value, sizeof(value));

            if (ret != sizeof(value)) {
                return kStatus_Fail;
            }
            return kStatus_Success;
        }

        std::pair<int, std::uint8_t> chargerRead(Registers registerAddress)
        {
            std::uint8_t value;
            auto status                      = kStatus_Success;
            batteryChargerAddress.subAddress = static_cast<std::uint32_t>(registerAddress);
            const auto ret                   = i2c->Read(batteryChargerAddress, &value, sizeof(value));

            if (ret != sizeof(value)) {
                status = kStatus_Fail;
            }
            return {status, value};
        }

        int chargerTopControllerWrite(Registers registerAddress, std::uint8_t value)
        {
            topControllerAddress.subAddress = static_cast<std::uint32_t>(registerAddress);
            const auto ret                  = i2c->Write(topControllerAddress, &value, sizeof(value));

            if (ret != sizeof(value)) {
                return kStatus_Fail;
            }
            return kStatus_Success;
        }

        std::pair<int, std::uint8_t> chargerTopControllerRead(Registers registerAddress)
        {
            std::uint8_t value;
            auto status                     = kStatus_Success;
            topControllerAddress.subAddress = static_cast<std::uint32_t>(registerAddress);
            const auto ret                  = i2c->Read(topControllerAddress, &value, sizeof(value));
            if (ret != sizeof(value)) {
                status = kStatus_Fail;
            }
            return {status, value};
        }

        BatteryRetval unlockProtectedChargerRegisters()
        {
            if (chargerWrite(Registers::CHG_CNFG_06, static_cast<std::uint8_t>(ChargerSettingsProtection::Disable)) !=
                kStatus_Success) {
                LOG_ERROR("Failed to unlock charger registers");
                return BatteryRetval::ChargerError;
            }
            return BatteryRetval::OK;
        }

        BatteryRetval lockProtectedChargerRegisters()
        {
            if (chargerWrite(Registers::CHG_CNFG_06, static_cast<std::uint8_t>(ChargerSettingsProtection::Enable)) !=
                kStatus_Success) {
                LOG_ERROR("Failed to lock charger registers");
                return BatteryRetval::ChargerError;
            }
            return BatteryRetval::OK;
        }

        void enableCharging()
        {
            if (chargerWrite(Registers::CHG_CNFG_00, static_cast<std::uint8_t>(ChargerMode::ChargerOnBuckOn)) !=
                kStatus_Success) {
                LOG_ERROR("Failed to enable charger");
            }
        }

        void disableCharging()
        {
            if (chargerWrite(Registers::CHG_CNFG_00, static_cast<std::uint8_t>(ChargerMode::ChargerOffBuckOn)) !=
                kStatus_Success) {
                LOG_ERROR("Failed to disable charger");
            }
        }

        void setMaxChargeCurrent(ChargeCurrentLimit limit)
        {
            unlockProtectedChargerRegisters();
            const auto value = static_cast<std::uint8_t>(limit);
            if (chargerWrite(Registers::CHG_CNFG_02, value) != kStatus_Success) {
                LOG_ERROR("Failed to set fast charge current");
            }
            lockProtectedChargerRegisters();
        }

        void setChargeTargetVoltage(ChargeTerminationVoltage voltage)
        {
            unlockProtectedChargerRegisters();
            const auto value = static_cast<std::uint8_t>(voltage) | VSYS_MIN;
            if (chargerWrite(Registers::CHG_CNFG_04, value) != kStatus_Success) {
                LOG_ERROR("Failed to set charge target voltage");
            }
            lockProtectedChargerRegisters();
        }

        void setTopOffConfiguration(ChargerTopOffCurrentThreshold current, ChargerTopOffTime time)
        {
            unlockProtectedChargerRegisters();
            const auto value = static_cast<std::uint8_t>(current) | static_cast<std::uint8_t>(time) |
                               static_cast<std::uint8_t>(ChargerBuckPeakCurrentLimit::mA2250);
            if (chargerWrite(Registers::CHG_CNFG_03, value) != kStatus_Success) {
                LOG_ERROR("Failed to set top-off charger config");
            }
            lockProtectedChargerRegisters();
        }

        void resetUSBCurrentLimit()
        {
            LOG_INFO("USB current limit reset to 500mA");
            setMaxBusCurrent(USBCurrentLimit::lim500mA);
        }

        void configureBatteryCharger()
        {
            setTopOffConfiguration(ChargerTopOffCurrentThreshold::mA125, ChargerTopOffTime::min30);
            setChargeTargetVoltage(ChargeTerminationVoltage::mV4350);
            resetUSBCurrentLimit();
            setMaxChargeCurrent(ChargeCurrentLimit::lim1600mA);
        }

        std::optional<CHG_DETAILS_01> getChargerDetails()
        {
            const auto [status, value] = chargerRead(Registers::CHG_DETAILS_01);
            if (status != kStatus_Success) {
                LOG_ERROR("Failed to get charger details");
                return std::nullopt;
            }
            return static_cast<CHG_DETAILS_01>(value & 0x0F);
        }

        BatteryRetval configureFuelGaugeBatteryModel()
        {
            auto status = fuelGaugeWrite(Registers::LearnCFG_REG, fuel_gauge_params::LearnCFG);
            status |= fuelGaugeWrite(Registers::FilterCFG_REG, fuel_gauge_params::FilterCFG);
            status |= fuelGaugeWrite(Registers::MiscCFG_REG, fuel_gauge_params::MiscCFG);
            status |= fuelGaugeWrite(Registers::RelaxCFG_REG, fuel_gauge_params::RelaxCFG);
            status |= fuelGaugeWrite(Registers::RCOMP0_REG, fuel_gauge_params::RCOMP0);
            status |= fuelGaugeWrite(Registers::TempCo_REG, fuel_gauge_params::TempCo);
            status |= fuelGaugeWrite(Registers::QRtable00_REG, fuel_gauge_params::QResidual00);
            status |= fuelGaugeWrite(Registers::QRtable10_REG, fuel_gauge_params::QResidual10);
            status |= fuelGaugeWrite(Registers::QRtable20_REG, fuel_gauge_params::QResidual20);
            status |= fuelGaugeWrite(Registers::QRtable30_REG, fuel_gauge_params::QResidual30);
            status |= fuelGaugeWrite(Registers::FullCAPNom_REG, fuel_gauge_params::FullCAPNom);
            status |= fuelGaugeWrite(Registers::FullCapRep_REG, fuel_gauge_params::FullCAPRep);
            status |= fuelGaugeWrite(Registers::DesignCap_REG, fuel_gauge_params::DesignCap);
            status |= fuelGaugeWrite(Registers::dQ_acc_REG, fuel_gauge_params::dQacc);
            status |= fuelGaugeWrite(Registers::dP_acc_REG, fuel_gauge_params::dPacc);
            status |= fuelGaugeWrite(Registers::ICHGTERM_REG, fuel_gauge_params::ICHGTerm);
            status |= fuelGaugeWrite(Registers::VEmpty_REG, fuel_gauge_params::V_empty);
            status |= fuelGaugeWrite(Registers::FullSOCthr_REG, fuel_gauge_params::FullSOCthr);

            if (status != kStatus_Success) {
                LOG_ERROR("Failed to configure fuel gauge battery model");
                return BatteryRetval::ChargerError;
            }
            return BatteryRetval::OK;
        }

        BatteryRetval resetFuelGaugeModel()
        {
            const auto [status, value] = fuelGaugeRead(Registers::CONFIG2_REG);
            if (status != kStatus_Success) {
                LOG_ERROR("Failed to read CONFIG2 register");
            }

            const std::uint16_t toWrite = value | static_cast<std::uint16_t>(CONFIG2::LdMdl);

            if (fuelGaugeWrite(Registers::CONFIG2_REG, toWrite) != kStatus_Success) {
                LOG_ERROR("Failed to reset fuel gauge model");
                return BatteryRetval::ChargerError;
            }
            return BatteryRetval::OK;
        }

        BatteryRetval setTemperatureThresholds(std::uint8_t minTemperatureDegrees, std::uint8_t maxTemperatureDegrees)
        {
            const std::uint16_t regVal =
                (static_cast<std::uint16_t>(maxTemperatureDegrees) << 8) | minTemperatureDegrees;
            if (fuelGaugeWrite(Registers::TALRT_Th_REG, regVal) != kStatus_Success) {
                LOG_ERROR("Failed to set temperature thresholds");
                return BatteryRetval::ChargerError;
            }
            return BatteryRetval::OK;
        }

        BatteryRetval setServiceVoltageThresholds(std::uint16_t minVoltage_mV, std::uint16_t maxVoltage_mV)
        {
            const std::uint16_t regVal = ((maxVoltage_mV / 20) << 8) | (minVoltage_mV / 20);

            if (fuelGaugeWrite(Registers::VALRT_Th_REG, regVal) != kStatus_Success) {
                LOG_ERROR("Failed to set service voltage thresholds");
                return BatteryRetval::ChargerError;
            }
            return BatteryRetval::OK;
        }

        BatteryRetval fillConfigRegisterValue()
        {
            const std::uint16_t regVal = static_cast<std::uint16_t>(CONFIG::Aen)      // Enable alerts
                                         | static_cast<std::uint16_t>(CONFIG::Ten)    // Enable temperature conversion
                                         | static_cast<std::uint16_t>(CONFIG::ETHRM); // External thermistor

            if (fuelGaugeWrite(Registers::CONFIG_REG, regVal) != kStatus_Success) {
                LOG_ERROR("Failed to fill CONFIG register");
                return BatteryRetval::ChargerError;
            }
            return BatteryRetval::OK;
        }

        BatteryRetval fillConfig2RegisterValue()
        {
            constexpr std::uint16_t regVal =
                static_cast<std::uint16_t>(CONFIG2::dSOCen) |  // SOC 1% change alert
                static_cast<std::uint16_t>(CONFIG2::TAlrtEn) | // Temperature alerts
                static_cast<std::uint16_t>(CONFIG2::OCVQen);   // Enable automatic empty compensation

            if (fuelGaugeWrite(Registers::CONFIG2_REG, regVal) != kStatus_Success) {
                LOG_ERROR("Failed to fill CONFIG2 register");
                return BatteryRetval::ChargerError;
            }
            return BatteryRetval::OK;
        }

        BatteryRetval configureTemperatureMeasurement()
        {
            if ((fuelGaugeWrite(Registers::TGAIN_REG, temperatureConversionGain) &
                 fuelGaugeWrite(Registers::TOFF_REG, temperatureConversionOffset)) != kStatus_Success) {
                LOG_ERROR("Failed to configure temperature measurement");
                return BatteryRetval::ChargerError;
            }
            return BatteryRetval::OK;
        }

        BatteryRetval enableTopIRQs()
        {
            constexpr std::uint8_t mask = ~(static_cast<std::uint8_t>(TOP_MASK::CHGR_INT_MASK) |
                                            static_cast<std::uint8_t>(TOP_MASK::FG_INT_MASK));

            if (chargerTopControllerWrite(Registers::TOP_CONTROLL_IRQ_MASK_REG, mask) != kStatus_Success) {
                LOG_ERROR("Failed to enable top-level controller IRQs");
                return BatteryRetval::ChargerError;
            }
            return BatteryRetval::OK;
        }

        BatteryRetval enableChargerIRQs()
        {
            constexpr std::uint8_t mask = ~(static_cast<std::uint8_t>(CHG_MASK::CHG_M));

            if (chargerWrite(Registers::CHG_INT_MASK, mask) != kStatus_Success) {
                LOG_ERROR("Failed to enable charger IRQs");
                return BatteryRetval::ChargerError;
            }
            return BatteryRetval::OK;
        }

        void initIRQPins()
        {
            /* Initialize MAX77818's INTB pin IRQ */
            constexpr drivers::DriverGPIOPinParams INTBPinConfig = {
                .dir      = drivers::DriverGPIOPinParams::Direction::Input,
                .irqMode  = drivers::DriverGPIOPinParams::InterruptMode::IntFallingEdge,
                .defLogic = 0,
                .pin      = static_cast<std::uint32_t>(BoardDefinitions::BATTERY_CHARGER_INTB_PIN)};
            chargerGpio =
                drivers::DriverGPIO::Create(static_cast<drivers::GPIOInstances>(BoardDefinitions::BATTERY_CHARGER_GPIO),
                                            drivers::DriverGPIOParams{});
            chargerGpio->ConfPin(INTBPinConfig);
            chargerGpio->EnableInterrupt(1 << static_cast<std::uint32_t>(BoardDefinitions::BATTERY_CHARGER_INTB_PIN));

            /* Initialize USB protector ~ACK pin IRQ */
            constexpr drivers::DriverGPIOPinParams USBAckPinConfig = {
                .dir      = drivers::DriverGPIOPinParams::Direction::Input,
                .irqMode  = drivers::DriverGPIOPinParams::InterruptMode::IntRisingOrFallingEdge,
                .defLogic = 0,
                .pin      = static_cast<std::uint32_t>(BoardDefinitions::USB_PROTECTOR_ACK_PIN)};
            protectorGpio = drivers::DriverGPIO::Create(
                static_cast<drivers::GPIOInstances>(BoardDefinitions::USB_PROTECTOR_GPIO), drivers::DriverGPIOParams{});
            protectorGpio->ConfPin(USBAckPinConfig);
            protectorGpio->EnableInterrupt(1 << static_cast<std::uint32_t>(BoardDefinitions::USB_PROTECTOR_ACK_PIN));
        }

        std::optional<int> getCellTemperature()
        {
            const auto [status, value] = fuelGaugeRead(Registers::TEMP_REG);
            if (status != kStatus_Success) {
                LOG_ERROR("Failed to read cell temperature");
                return std::nullopt;
            }
            // Round to integer by stripping fractions
            const std::uint8_t temperatureInt = value >> 8;
            return utils::twosComplimentToInt(temperatureInt);
        }

        void onChargingFinished()
        {
            LOG_DEBUG("Charging finished");
        }

        void processTemperatureRange(TemperatureRanges temperatureRange)
        {
            switch (temperatureRange) {
            case TemperatureRanges::Cdeg1to15:
                LOG_DEBUG("1-15C cell temperature range, charging with 4.35V@300mA");
                enableCharging();
                setChargeTargetVoltage(ChargeTerminationVoltage::mV4350);
                setMaxChargeCurrent(ChargeCurrentLimit::lim300mA);
                break;
            case TemperatureRanges::Cdeg15to30:
                LOG_DEBUG("15-30C cell temperature range, charging with 4.35V@1600mA");
                enableCharging();
                setChargeTargetVoltage(ChargeTerminationVoltage::mV4350);
                setMaxChargeCurrent(ChargeCurrentLimit::lim1600mA);
                break;
            case TemperatureRanges::Cdeg30to35:
                LOG_DEBUG("30-35C cell temperature range, charging with 4.35V@650mA");
                enableCharging();
                setChargeTargetVoltage(ChargeTerminationVoltage::mV4350);
                setMaxChargeCurrent(ChargeCurrentLimit::lim650mA); // Derate to prevent further temperature rise
                break;
            case TemperatureRanges::Cdeg35to45:
                LOG_DEBUG("35 to 45 cell temperature range, charging with 4.10V@1600mA");
                enableCharging();
                setChargeTargetVoltage(ChargeTerminationVoltage::mV4100);
                setMaxChargeCurrent(ChargeCurrentLimit::lim1600mA);
                break;
            case TemperatureRanges::Cold:
                LOG_DEBUG("Cell temperature below 1C, charging disabled");
                disableCharging();
                break;
            case TemperatureRanges::Hot:
                LOG_DEBUG("Cell temperature above 45C, charging disabled");
                disableCharging();
                break;
            default:
                LOG_DEBUG("Unhandled battery temperature range");
                break;
            }

            setTemperatureThresholds(temperatureRanges.at(temperatureRange).alertLow,
                                     temperatureRanges.at(temperatureRange).alertHigh);
        }

        FuelGaugeConfig::RetCode writeFuelGaugeRegisters(const std::vector<Register> &configData)
        {
            if (configData.size() != fuelGaugeRegistersCount) {
                return FuelGaugeConfig::RetCode::DataSizeError;
            }

            for (auto i = 0; i < fuelGaugeRegistersCount; ++i) {
                if (fuelGaugeWrite(static_cast<Registers>(i), configData[i]) != kStatus_Success) {
                    return FuelGaugeConfig::RetCode::WritingRegisterError;
                }
            }
            return FuelGaugeConfig::RetCode::OK;
        }

        FuelGaugeConfig::RetCode readFuelGaugeRegisters(std::vector<Register> &configData)
        {
            for (auto i = 0; i < fuelGaugeRegistersCount; ++i) {
                const auto &regVal = fuelGaugeRead(static_cast<Registers>(i));
                if (regVal.first != kStatus_Success) {
                    return FuelGaugeConfig::RetCode::ReadingRegisterError;
                }
                configData.push_back(regVal.second);
            }
            return FuelGaugeConfig::RetCode::OK;
        }

        FuelGaugeConfig::RetCode storeFuelGaugeConfiguration()
        {
            std::vector<Register> configData;
            if (const auto retVal = readFuelGaugeRegisters(configData); retVal != FuelGaugeConfig::RetCode::OK) {
                LOG_ERROR("Failed to read fuel gauge registers: %s", magic_enum::enum_name(retVal).data());
                return retVal;
            }
            if (const auto retVal = fuelGaugeConfig.storeConfiguration(configData);
                retVal != FuelGaugeConfig::RetCode::OK) {
                LOG_ERROR("Failed to store fuel gauge configuration: %s", magic_enum::enum_name(retVal).data());
                return retVal;
            }
            if (const auto retVal = fuelGaugeConfig.verifyStoredConfiguration(configData);
                retVal != FuelGaugeConfig::RetCode::OK) {
                LOG_ERROR("Verification of fuel gauge config file failed: %s", magic_enum::enum_name(retVal).data());
                return retVal;
            }

            const auto soc = getBatteryLevelFromRegisterValue(configData[static_cast<Register>(Registers::RepSOC_REG)]);
            LOG_INFO("Fuel gauge configuration saved successfully (RawSoC: %d)", soc);
            return FuelGaugeConfig::RetCode::OK;
        }

        FuelGaugeConfig::RetCode loadConfiguration()
        {
            // First, we load the default battery configuration
            if (configureFuelGaugeBatteryModel() == BatteryRetval::OK) {
                resetFuelGaugeModel();
            }
            else {
                LOG_ERROR("Failed to configure fuel gauge battery model");
                return FuelGaugeConfig::RetCode::ConfigFuelGaugeModelError;
            }

            const auto batteryLevelAfterDefaultConfiguration = getBatteryLevel();
            if (batteryLevelAfterDefaultConfiguration.has_value()) {
                rawSoc.update(batteryLevelAfterDefaultConfiguration.value());
            }

            // Then we read the battery configuration from the saved file
            std::vector<Register> readConfigData;
            if (const auto retVal = fuelGaugeConfig.loadConfiguration(readConfigData);
                retVal != FuelGaugeConfig::RetCode::OK) {
                // If there is a problem with reading the data, leave the default configuration and exit
                LOG_ERROR("Failed to read fuel gauge configuration from the file: %s",
                          magic_enum::enum_name(retVal).data());
                storeFuelGaugeConfiguration();
                return FuelGaugeConfig::RetCode::OK;
            }

            // If the difference in SOC readings is less than 'maxSocPercentageError' then load the configuration read
            // from the file
            const auto savedBatteryLevel =
                getBatteryLevelFromRegisterValue(readConfigData[static_cast<Register>(Registers::RepSOC_REG)]);
            if (batteryLevelAfterDefaultConfiguration.has_value() &&
                !isSocDataDiscrepancy(batteryLevelAfterDefaultConfiguration.value(), savedBatteryLevel)) {
                if (const auto retVal = writeFuelGaugeRegisters(readConfigData);
                    retVal != FuelGaugeConfig::RetCode::OK) {
                    LOG_ERROR("Failed to configure fuel gauge: %s", magic_enum::enum_name(retVal).data());
                    return retVal;
                }
                resetFuelGaugeModel();
            }
            else {
                LOG_WARN("The discrepancy between SOC from the file (%d) and current value (%d) is too large, loading "
                         "initial fuel gauge config",
                         savedBatteryLevel,
                         batteryLevelAfterDefaultConfiguration.value());
                storeFuelGaugeConfiguration();
            }
            return FuelGaugeConfig::RetCode::OK;
        }

        bool levelSocToStore(const units::SOC soc, std::uint16_t percentLevelDelta)
        {
            return (soc % percentLevelDelta) == 0;
        }
    } // namespace

    int init()
    {
        drivers::DriverI2CParams i2cParams{};
        i2cParams.baudrate = static_cast<std::uint32_t>(BoardDefinitions::BATTERY_CHARGER_I2C_BAUDRATE);
        i2c = drivers::DriverI2C::Create(static_cast<drivers::I2CInstances>(BoardDefinitions::BATTERY_CHARGER_I2C),
                                         i2cParams);

        configureBatteryCharger();

        // Check power-on reset bit
        const auto [status, registerValue] = fuelGaugeRead(Registers::STATUS_REG);
        if (status != kStatus_Success) {
            LOG_INFO("Failed to check POR bit!");
        }

        if (static_cast<bool>(registerValue & static_cast<std::uint16_t>(STATUS::POR))) {
            LOG_INFO("Initializing battery fuel gauge model");
            loadConfiguration();
        }

        setServiceVoltageThresholds(minVoltagemV, maxVoltagemV);

        fillConfigRegisterValue();
        fillConfig2RegisterValue();
        configureTemperatureMeasurement();

        checkTemperatureRange();

        // Short time to synchronize after configuration
        vTaskDelay(pdMS_TO_TICKS(chargerSyncTimeMs));

        clearAllChargerIRQs();
        clearFuelGaugeIRQ(static_cast<std::uint16_t>(BatteryINTBSource::All));
        enableTopIRQs();
        enableChargerIRQs();
        initIRQPins();

        return kStatus_Success;
    }

    void deinit()
    {
        resetUSBCurrentLimit();
        storeFuelGaugeConfiguration();

        protectorGpio->DisableInterrupt(1 << static_cast<std::uint32_t>(BoardDefinitions::USB_PROTECTOR_ACK_PIN));
        chargerGpio->DisableInterrupt(1 << static_cast<std::uint32_t>(BoardDefinitions::BATTERY_CHARGER_INTB_PIN));

        i2c.reset();
        protectorGpio.reset();
        chargerGpio.reset();
    }

    void storeBatteryLevelChange(const units::SOC newSocValue)
    {
        if (rawSoc.update(newSocValue)) {
            return;
        }

        units::SOC percentLevelDelta;

        const auto status = getChargeStatus();
        switch (status) {
        case BatteryRetval::ChargerCharging:
            percentLevelDelta = chargingSocDelta;
            break;

        default:
            percentLevelDelta = dischargingSocDelta;
            break;
        }

        if (levelSocToStore(newSocValue, percentLevelDelta)) {
            storeFuelGaugeConfiguration();
        }
    }

    std::optional<units::SOC> getBatteryLevel()
    {
        const auto readout = fuelGaugeRead(Registers::RepSOC_REG);
        if (readout.first != kStatus_Success) {
            LOG_ERROR("Failed to get battery level");
            return std::nullopt;
        }

        auto soc = getBatteryLevelFromRegisterValue(readout.second);
        if (soc > fullyChargedSOC) {
            // Sometimes MAX77818 can return SOC > 100% when config file is missing
            // or SOC is based on voltage, so we need to truncate value.
            LOG_WARN("Raw SOC value has been truncated (value read: %d)", soc);
            soc = fullyChargedSOC;
        }
        return soc;
    }

    TemperatureRanges getTemperatureRange()
    {
        const auto temperature = getCellTemperature();
        if (!temperature.has_value()) {
            return TemperatureRanges::Unknown;
        }

        LOG_DEBUG("Cell temperature: %dC", temperature.value());

        for (const auto &[range, thresholds] : temperatureRanges) {
            if ((temperature > thresholds.lowTemperatureThreshold) &&
                (temperature <= thresholds.highTemperatureThreshold)) {
                return range;
            }
        }

        return TemperatureRanges::Unknown;
    }

    BatteryRetval getChargeStatus()
    {
        BatteryRetval retVal{};

        // Read register to clear pending interrupts
        const auto IRQSource = chargerRead(Registers::CHG_INT_REG);
        if (IRQSource.first != kStatus_Success) {
            LOG_ERROR("Failed to read charger INT source");
        }

        const auto chargerStatus = chargerRead(Registers::CHG_INT_OK);
        if (chargerStatus.first != kStatus_Success) {
            LOG_ERROR("Failed to read charger status");
            return BatteryRetval::ChargerError;
        }

        const auto chargerDetails = getChargerDetails();
        if (!chargerDetails.has_value()) {
            return BatteryRetval::ChargerError;
        }

        const auto chargingSetup = chargerRead(Registers::CHG_CNFG_00);
        if (chargingSetup.first != kStatus_Success) {
            LOG_ERROR("Failed to read charging setup");
            return BatteryRetval::ChargerError;
        }

        if (isChargerInputValid(chargerStatus.second)) {
            retVal = BatteryRetval::ChargerCharging;
        }
        else {
            retVal = BatteryRetval::ChargerNotCharging;
        }

        switch (chargerDetails.value()) {
        case CHG_DETAILS_01::CHARGER_DONE:
            retVal = BatteryRetval::ChargingDone;
            onChargingFinished();
            break;

        case CHG_DETAILS_01::CHARGER_OFF:
            if (chargingSetup.second != static_cast<std::uint8_t>(ChargerMode::ChargerOnBuckOn)) {
                if (isChargerInputValid(chargerStatus.second)) {
                    retVal = BatteryRetval::ChargerPluggedNotCharging;
                }
                else {
                    retVal = BatteryRetval::ChargerNotCharging;
                }
            }
            break;

        case CHG_DETAILS_01::CHARGER_OFF_OVERHEATED:
            retVal = BatteryRetval::ChargerNotCharging;
            LOG_WARN("Not charging due to exceeded junction temperature");
            break;

        case CHG_DETAILS_01::CHARGER_OFF_WATCHDOG_EXPIRED:
            retVal = BatteryRetval::ChargerNotCharging;
            LOG_WARN("Not charging due to expired watchdog timer");
            break;

        case CHG_DETAILS_01::CHARGER_PREQUALIFICATION:
        case CHG_DETAILS_01::CHARGER_CC:
        case CHG_DETAILS_01::CHARGER_CV:
        case CHG_DETAILS_01::CHARGER_TOPOFF:
            retVal = BatteryRetval::ChargerCharging;
            break;

        case CHG_DETAILS_01::CHARGER_TIMER_FAULT:
        case CHG_DETAILS_01::CHARGER_BATTERY_DETECT:
            retVal = BatteryRetval::ChargerError;
            break;

        default:
            LOG_ERROR("Unhandled charger details value: 0x%02X", static_cast<std::uint8_t>(chargerDetails.value()));
            break;
        }

        if (!lastChargerDetails.has_value()) {
            LOG_INFO("Initial charger state: %s", magic_enum::enum_name(chargerDetails.value()).data());
            lastChargerDetails = chargerDetails;
        }
        else if (chargerDetails != lastChargerDetails) {
            LOG_INFO("Charger state changed: %s -> %s",
                     magic_enum::enum_name(lastChargerDetails.value()).data(),
                     magic_enum::enum_name(chargerDetails.value()).data());
            lastChargerDetails = chargerDetails;
        }

        return retVal;
    }

    Register getStatusRegister()
    {
        const auto [status, value] = fuelGaugeRead(Registers::STATUS_REG);
        if (status != kStatus_Success) {
            LOG_ERROR("Failed to read STATUS register");
        }
        return value;
    }

    void clearAllChargerIRQs()
    {
        const auto [status, value] = chargerRead(Registers::CHG_INT_REG);
        if (status != kStatus_Success) {
            LOG_ERROR("Failed to read charger IRQs register");
        }

        if (value != 0) {
            // Write zero to clear IRQ sources
            if (chargerWrite(Registers::CHG_INT_REG, 0) != kStatus_Success) {
                LOG_ERROR("Failed to clear charger IRQs");
            }
        }
    }

    void clearFuelGaugeIRQ(std::uint16_t intToClear)
    {
        const auto readout          = getStatusRegister();
        const std::uint16_t toWrite = readout & (~intToClear);
        if (fuelGaugeWrite(Registers::STATUS_REG, toWrite) != kStatus_Success) {
            LOG_ERROR("Failed to clear fuel gauge IRQ");
        }
    }

    void checkTemperatureRange()
    {
        processTemperatureRange(getTemperatureRange());
    }

    std::optional<std::uint8_t> getTopControllerINTSource()
    {
        const auto [status, value] = chargerTopControllerRead(Registers::TOP_CONTROLL_IRQ_SRC_REG);
        if (status != kStatus_Success) {
            LOG_ERROR("Failed to read interrupt source");
            return std::nullopt;
        }
        return value;
    }

    void setMaxBusCurrent(USBCurrentLimit limit)
    {
        const auto value = static_cast<std::uint8_t>(limit);
        if (chargerWrite(Registers::CHG_CNFG_09, value) != kStatus_Success) {
            LOG_ERROR("Failed to set maximum USB current");
        }
    }

    std::optional<int> getVoltageFilteredMeasurement()
    {
        const auto [status, value] = fuelGaugeRead(Registers::AvgVCELL_REG);
        if (status != kStatus_Success) {
            LOG_ERROR("Failed to get filtered voltage measurement");
            return std::nullopt;
        }
        return static_cast<int>(value * voltageSenseGain);
    }

    std::optional<int> getAvgCurrent()
    {
        const auto [status, value] = fuelGaugeRead(Registers::AvgCurrent_REG);
        if (status != kStatus_Success) {
            LOG_ERROR("Failed to get average current measurement");
            return std::nullopt;
        }
        return static_cast<int>(utils::twosComplimentToInt(value) * currentSenseGain);
    }

    std::optional<int> getCurrentMeasurement()
    {
        const auto [status, value] = fuelGaugeRead(Registers::Current_REG);
        if (status != kStatus_Success) {
            LOG_ERROR("Failed to get current measurement");
            return std::nullopt;
        }
        return static_cast<int>(utils::twosComplimentToInt(value) * currentSenseGain);
    }

    std::optional<MaxMinVolt> getMaxMinVolt()
    {
        const auto [status, value] = fuelGaugeRead(Registers::MaxMinVolt_REG);
        if (status != kStatus_Success) {
            LOG_ERROR("Failed to get MaxMin voltage measurement");
            return std::nullopt;
        }

        MaxMinVolt ret;
        ret.maxMilliVolt = ((value & 0xFF00) >> 8) * maxMinMilliVoltGain;
        ret.minMilliVolt = (value & 0xFF) * maxMinMilliVoltGain;
        return ret;
    }

    void printFuelGaugeInfo()
    {
        const auto maxMinVoltage = getMaxMinVolt().value_or(MaxMinVolt{0, 0});

        LOG_INFO("Fuel Gauge info:");
        LOG_INFO("\tAvgVCell: %dmV", getVoltageFilteredMeasurement().value_or(0));
        LOG_INFO("\tMaxVolt: %dmV", maxMinVoltage.maxMilliVolt);
        LOG_INFO("\tMinVolt: %dmV", maxMinVoltage.minMilliVolt);
        LOG_INFO("\tAvgCurrent: %dmA", getAvgCurrent().value_or(0));
        LOG_INFO("\tRawSoC: %d%%", getBatteryLevel().value_or(0));
    }

    bool isChargerPlugged()
    {
        return (protectorGpio->ReadPin(static_cast<std::uint32_t>(BoardDefinitions::USB_PROTECTOR_ACK_PIN)) == 0);
    }
} // namespace bsp::battery_charger
