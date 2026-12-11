#include "master_i2c.h"
#include "Logging.h"
#include <Wire.h>
#include <Arduino.h>
#include "setup.h"
#include "core/alarm.h"

// https://github.com/lammertb/libcrc/blob/600316a01924fd5bb9d47d535db5b8f3987db178/src/crc8.c

// https://gist.github.com/brimston3/83cdeda8f7d2cf55717b83f0d32f9b5e
// https://www.onlinegdb.com/online_c++_compiler
// Dallas CRC x8+x5+x4+1
uint8_t crc_8(unsigned char *b, size_t num_bytes, uint8_t crc)
{
    while (num_bytes--)
    {
        uint8_t inbyte = *b++;
        for (uint8_t i = 8; i; i--)
        {
            uint8_t mix = (crc ^ inbyte) & 0x01;
            crc >>= 1;
            if (mix)
                crc ^= 0x8C;
            inbyte >>= 1;
        }
    }
    return crc;
}

MasterI2C::MasterI2C(): i2c_busy(false)
{}

void MasterI2C::begin()
{
    Wire.begin(SDA_PIN, SCL_PIN);
    Wire.setClock(100000L);
    Wire.setClockStretchLimit(2500L); // Иначе связь с Attiny не надежная будут FF FF в хвосте посылки
}

bool MasterI2C::sendCmd(uint8_t cmd)
{
    return sendData(&cmd, 1);
}

bool MasterI2C::sendData(uint8_t *buf, size_t size)
{
    uint8_t i;
    Wire.beginTransmission(I2C_SLAVE_ADDR);
    for (i = 0; i < size; i++)
    {
        if (Wire.write(buf[i]) != 1)
        {
            LOG_ERROR(F("I2C transmitting fail."));
            return false;
        }
    }
    int err = Wire.endTransmission(true);
    if (err != 0)
    {
        LOG_ERROR(F("end error:") << err);
        return false;
    }

    return true;
}

/**
 * @brief Чтение одного байта
 * 
 * @param value приемник
 * @param crc контрольная сумма
 * @return true прочитано успешно
 * @return false данные не прочитаны
 */
bool MasterI2C::getByte(uint8_t &value, uint8_t &crc)
{
    if (Wire.requestFrom(I2C_SLAVE_ADDR, 1) != 1)
    {
        LOG_ERROR(F("RequestFrom failed"));
        return false;
    }
    value = Wire.read();
    crc = crc_8(&value, 1, crc);
    return true;
}

bool MasterI2C::getUint16(uint16_t &value, uint8_t &crc)
{

    uint8_t i1, i2;
    if (getByte(i1, crc) && getByte(i2, crc))
    {
        value = i2;
        value = value << 8;
        value |= i1;
        return true;
    }
    return false;
}

bool MasterI2C::getUint(uint32_t &value, uint8_t &crc)
{

    uint8_t i1, i2, i3, i4;
    if (getByte(i1, crc) && getByte(i2, crc) && getByte(i3, crc) && getByte(i4, crc))
    {
        value = i4;
        value = value << 8;
        value |= i3;
        value = value << 8;
        value |= i2;
        value = value << 8;
        value |= i1;
        // Собирать одним выражением нельзя: uint8_t повышается до int,
        // и байт >= 0x80, сдвинутый на 24, попадает в знаковый бит int
        return true;
    }
    return false;
}

bool MasterI2C::getMode(uint8_t &mode)
{
    BusyGuard guard(i2c_busy);

    uint8_t crc = INIT_ATTINY_CRC;

    mode = TRANSMIT_MODE;
    if (!sendCmd('M') || !getByte(mode, crc))
    {
        LOG_ERROR(F("Attiny not found."));
        return false;
    }
    LOG_INFO("mode: " << mode);
    return true;
}

/**
 * @brief Чтение данных с прибора.
 * 
 * Данные читаются в буффер, до контрольной суммы включительно. 
 * При успешном чтении расчитанная контрольная сумма должна быть равно 0, 
 * в противном случае во время чтения произошла ошибка.
 * 
 * @param data Структура для заполнения данными
 * @return true прочитанно успешно.
 * @return false произошла ошибка
 */
bool MasterI2C::getAttinyData(AttinyData &data)
{
    BusyGuard guard(i2c_busy);
    uint8_t crc = INIT_ATTINY_CRC;

    if (!sendCmd('B'))
    {
        LOG_ERROR(F("Send CMD failed"));
        return false;
    }

    uint8_t dummy = INIT_ATTINY_CRC;
    bool good = getByte(data.version, crc);

    LOG_INFO(F("attiny firmware ver: ") << data.version);

    if (data.version < 29)
    {
        init_crc = 0; // в версиях <29 инициализация идет нулём
        crc = 0;
        crc = crc_8(&data.version, 1, crc);
    }

    good &= getByte(data.service, crc);
    data.on_pulse0 = (data.service >> 6) & 1;
    data.on_pulse1 = (data.service >> 7) & 1;
    data.stop0 = consumption_stopped(data.service, INPUT0_RED, data.version);
    data.stop1 = consumption_stopped(data.service, INPUT1_BLUE, data.version);
    data.service &= ATTINY_SERVICE_MASK;

    good &= getUint16(data.voltage, crc);
    good &= getByte(data.attiny_flags, crc);
    good &= getByte(data.setup_started_counter, crc);

    good &= getByte(data.resets, crc);
    good &= getByte(data.model, crc);
    good &= getByte(data.counter_type0, crc);
    good &= getByte(data.counter_type1, crc);

    good &= getUint(data.impulses0, crc);
    good &= getUint(data.impulses1, crc);

    good &= getUint16(data.adc0, crc);
    good &= getUint16(data.adc1, crc);

    good &= getByte(data.crc, dummy);

    if (good)
    {
        LOG_INFO(F("v") << data.version
        << F(" service:") << data.service
        << F(" on_pulse0:") << data.on_pulse0
        << F(" on_pulse1:") << data.on_pulse1
        << F(" voltage:") << data.voltage
        << F(" flags:") << data.attiny_flags
        << F(" alarm0:") << alarm_bits(data.attiny_flags, INPUT0_RED, data.version)
        << F(" alarm1:") << alarm_bits(data.attiny_flags, INPUT1_BLUE, data.version)
        << F(" stop0:") << data.stop0
        << F(" stop1:") << data.stop1
        << F(" setups:") << data.setup_started_counter
        << F(" resets:") << data.resets
        << F(" model:") << data.model
        << F(" crc:") << data.crc);

        LOG_INFO(F(" ctype0:") << data.counter_type0 
        << F(" imp0:") << data.impulses0 
        << F(" adc0:") << data.adc0);

        LOG_INFO(F(" ctype1:") << data.counter_type1 
        << F(" imp1:") << data.impulses1 
        << F(" adc1:") << data.adc1);

        if (data.crc != crc)
        {
            LOG_ERROR(F("!!! CRC wrong !!!!, go to sleep"));
        }
        else
        {
            if (data.version >= 30)
                return true;

            LOG_ERROR(F("ATTINY: unsupported firmware ver.") << data.version);
        }
    }
    LOG_ERROR(F("Data failed"));
    return false;
}

bool MasterI2C::setWakeUpPeriod(uint16_t period)
{
    BusyGuard guard(i2c_busy);
    uint8_t txBuf[4];

    txBuf[0] = 'S';
    txBuf[1] = (uint8_t)(period >> 8);
    txBuf[2] = (uint8_t)(period);
    txBuf[3] = crc_8(&txBuf[1], 2, INIT_ATTINY_CRC);

    if (!sendData(txBuf, 4))
    {
        return false;
    }
    return true;
}

bool MasterI2C::setCountersType(const uint8_t type0, const uint8_t type1)
{
    BusyGuard guard(i2c_busy);
    uint8_t txBuf[4];

    txBuf[0] = 'C';
    txBuf[1] = type0;
    txBuf[2] = type1;
    txBuf[3] = crc_8(&txBuf[1], 2, INIT_ATTINY_CRC);

    // attiny пишет типы в EEPROM прямо в обработчике I2C и на это время
    // перестаёт отвечать: вторая команда подряд получает NACK
    for (uint8_t attempt = 0; attempt < COUNTER_TYPES_ATTEMPTS; attempt++)
    {
        if (sendData(txBuf, 4))
        {
            return true;
        }
        delay(COUNTER_TYPES_RETRY_MS);
    }
    return false;
}

bool MasterI2C::clearCounters()
{
    BusyGuard guard(i2c_busy);

    // Сразу после 'C' attiny ещё пишет типы в EEPROM и отвечает NACK
    for (uint8_t attempt = 0; attempt < COUNTER_TYPES_ATTEMPTS; attempt++)
    {
        if (sendCmd('R'))
        {
            return true;
        }
        delay(COUNTER_TYPES_RETRY_MS);
    }
    return false;
}

/*
Пороги тревог и снятие для attiny (issue #202).

Уходят в каждом сеансе, как и период пробуждения: у attiny они живут в ОЗУ,
а EEPROM там занята показаниями и конфигурацией входов.

Маска снятия едет тем же кадром - это одна тема, а не две, и отдельная
команда стоила бы attiny больше флеша, чем весь этот байт. Маска обязана
быть одноразовой: выставили в одном сеансе, дальше шлём ноль, иначе тревога
снималась бы каждый раз заново и новая не поднялась бы никогда.

    0..11  на канал: quantum_ticks, leak_quanta, vol_pulses
    12     маска снятия: биты 0-2 канал 0, биты 3-5 канал 1
    13     CRC8
*/
bool MasterI2C::setAlarmConfig(const AlarmThresholds &ch0, const AlarmThresholds &ch1,
                               const uint8_t reset_mask)
{
    BusyGuard guard(i2c_busy);
    uint8_t txBuf[15];

    txBuf[0] = 'A';

    const AlarmThresholds *ch[2] = {&ch0, &ch1};
    uint8_t i = 1;
    for (uint8_t c = 0; c < 2; c++)
    {
        txBuf[i++] = (uint8_t)(ch[c]->quantum_ticks >> 8);
        txBuf[i++] = (uint8_t)(ch[c]->quantum_ticks);
        txBuf[i++] = (uint8_t)(ch[c]->leak_quanta >> 8);
        txBuf[i++] = (uint8_t)(ch[c]->leak_quanta);
        txBuf[i++] = (uint8_t)(ch[c]->vol_pulses >> 8);
        txBuf[i++] = (uint8_t)(ch[c]->vol_pulses);
    }

    txBuf[13] = reset_mask;
    txBuf[14] = crc_8(&txBuf[1], 13, INIT_ATTINY_CRC);

    return sendData(txBuf, sizeof(txBuf));
}

/*
Пороги остановки расхода для attiny, минуты.

Отдельной командой: кадр 'A' занял весь приёмный буфер attiny, в нём 15 байт,
а следующий байт она отвергает.

    0..1  канал 0, старшим байтом вперёд
    2..3  канал 1
    4     CRC8
*/
bool MasterI2C::setStopConfig(const uint16_t stop0, const uint16_t stop1)
{
    BusyGuard guard(i2c_busy);
    uint8_t txBuf[6];

    txBuf[0] = 'H';
    txBuf[1] = (uint8_t)(stop0 >> 8);
    txBuf[2] = (uint8_t)(stop0);
    txBuf[3] = (uint8_t)(stop1 >> 8);
    txBuf[4] = (uint8_t)(stop1);
    txBuf[5] = crc_8(&txBuf[1], 4, INIT_ATTINY_CRC);

    return sendData(txBuf, sizeof(txBuf));
}

/*
Тревога доставлена получателю: attiny может перестать будить нас (issue #202).
*/
bool MasterI2C::confirmAlarm()
{
    BusyGuard guard(i2c_busy);
    return sendCmd('K');
}

bool MasterI2C::extendWakeUp()
{
    BusyGuard guard(i2c_busy);
    return sendCmd('E');
}

bool MasterI2C::updateVoltage()
{
    BusyGuard guard(i2c_busy);
    return sendCmd('V');
}

bool MasterI2C::setTransmitMode()
{
    BusyGuard guard(i2c_busy);
    return sendCmd('T');
}

bool MasterI2C::setSetupMode()
{
    BusyGuard guard(i2c_busy);
    return sendCmd('P');
}

bool MasterI2C::setSleep()
{
    BusyGuard guard(i2c_busy);
    return sendCmd('Z');
}
