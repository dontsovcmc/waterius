#ifndef _WATERIUS_SETUP_h
#define _WATERIUS_SETUP_h

#include <Arduino.h>

/*
    Классический Ватериус
 */
#define WATERIUS_MODEL_1 0

/*
    Ватериус 2
*/
#define WATERIUS_MODEL_2 2


/*
    Включение логирования
    3 pin TX -> RX (TTL-USB 3.3 или 5в), 9600 8N1
    При логировании не работает счетчик2 на 3-м пине (Вход 2).

    #define LOG_ON
*/

/*
    Включение отладки сигнала со счетчиков на пин питания ESP
    
    #define COUNTER_DEBUG
*/

#ifndef LOG_ON
#define LOG_BEGIN(x)
#define LOG(x)
#else
#undef LOG_BEGIN
#undef LOG

// TinyDebugSerial на PB3 только в attiny85, 1MHz
#include "TinyDebugSerial.h"
#define LOG_BEGIN(x) DDRB |= _BV(3); mySerial.begin(x)
#define LOG(x)                \
    mySerial.print(millis()); \
    mySerial.print(F(" : ")); \
    mySerial.println(x);
#endif

/*
   1 минута примерно равна 240 пробуждениям
*/
#define ONE_MINUTE 240L

/*
    Период опроса входов, мс: то же пробуждение, из которого сложены ONE_MINUTE.
*/
#define POLL_PERIOD_MSEC 250

/*
    Период отправки данных на сервер: 15 минут в пробуждениях watchdog.
*/
#define WAKEUP_PERIOD_DEFAULT 15L * ONE_MINUTE

/*
    Период после заводского сброса (команда 'R'), сутки: ненастроенное
    устройство отправлять нечего и некуда, а батарею каждое пробуждение ест.
*/
#define WAKEUP_PERIOD_RESET 1440L * ONE_MINUTE


/*
    Аварийное отключение, если ESP зависнет и не пришлет команду "сон".
*/
#define WAIT_ESP_MSEC 120000UL

/*
    Сколько милисекунд пользователь может
    настраивать ESP. Если не закончил, питание ESP выключится.
*/
#define SETUP_TIME_MSEC 600000UL

/*
    время долгого нажатия кнопки, милисекунд
*/
#define LONG_PRESS_MSEC 2000

/*
    Пауза мс между командой ЕСП "ухожу спать" и снятием питания:
    ЕСП должен успеть уйти в deep sleep.
*/
#define DELAY_SENT_SLEEP 20

/*
    Сколько миллисекунд после подачи питания загрузка ЕСП считается первой.
    ЕСП успевает спросить данные за ~300мс, так что запас шестнадцатикратный.

    Имя называет измеряемый порог, а не вывод: attiny умеет сказать только
    "питание подано дольше", а перезагрузилась ЕСП или нет решает она сама.
*/
#define ESP_POWERED_LONG_MSEC 5000UL

/*
    Раскладка байта Header.flags:

      бит 0    - ESP_POWERED_LONG: питание ЕСП подано дольше
                 ESP_POWERED_LONG_MSEC (issue #354)
      биты 1-3 - тревоги входа 0: FLOW, LEAK, WET (issue #202)
      биты 4-6 - тревоги входа 1
      бит 7    - резерв

    Тревоги уложены сюда, а не в новое поле, чтобы Header остался прежних
    24 байт: ЕСП читает фиксированный список полей и сверяет CRC, так что
    лишний байт означал бы неработающую связь со всем парком старых attiny.
    Цена решения - свободный бит остался один. Остановка расхода легла в
    свободные биты байта service, следующая тревога потребует расширения
    Header и новой версии протокола.
*/
#define HEADER_FLAG_ESP_POWERED_LONG 0x01
#define HEADER_ALARM_SHIFT0 1
#define HEADER_ALARM_SHIFT1 4
#define HEADER_ALARM_MASK 0x07
       

struct Data
{
    uint32_t value0;
    uint32_t value1;
};

struct CounterTypes
{
    uint8_t type0; // тип входа
    uint8_t type1;
};

struct ADCLevel
{
    uint16_t adc0;
    uint16_t adc1;
};

struct Config
{
    uint8_t setup_started_counter;      // Включение режима настройки
    uint8_t resets;                     // Количество перезагрузок
    uint8_t model;                      // Модификация: 0 - Обычный Ватериус, 2 - Ватериус2
    CounterTypes types;                 // Типы входов счетчиков
};

struct Header
{

    /*
    Версия прошивки
    */
    uint8_t version;

    /*
    Причина перезагрузки (регистр MCUSR datasheet 8.5.1):
         0001 - PORF: Power-on Reset Flag. Напряжение питания было низкое или 0.
         0010 - EXTRF: External Reset Flag. Пин ресет был в низком уровне.
         0100 - BORF: Brown-out Reset Flag. Напряжение питание было ниже требуемого.
         1000 - WDRF: Watchdog Reset Flag. Завершение работы таймера.

    8  - 1000 - WDRF
    9  - 1001 - WDRF + PORF
    10 - 1010 - WDRF + EXTRF
    */
    uint8_t service: 4;      // биты 0-3: причина перезагрузки
    uint8_t stop0: 1;        // бит 4: остановка расхода на входе 0
    uint8_t stop1: 1;        // бит 5: остановка расхода на входе 1
    uint8_t on_pulse0: 1;    // бит 6: импульс на входе 0
    uint8_t on_pulse1: 1;    // бит 7: импульс на входе 1

    /*
    Напряжение питания Attiny85 в мВ
    */
    uint16_t voltage;

    /*
    Флаги состояния и тревоги, см. HEADER_FLAG_* и HEADER_ALARM_*. Байт лежал
    резервом "для совместимости с 0.10.0" и у старых прошивок всегда нулевой,
    поэтому ЕСП отличает его по версии прошивки.
    */
    uint8_t flags;

    /*
    Конфигурация
    */
    Config config;

    /*
    Текущие данные
    */
    Data data;           // 8 байт
    ADCLevel adc;        // 4 байта

    // HEADER_DATA_SIZE

    uint8_t crc;
    uint8_t reserved3;
}; // 24 байт

#define HEADER_DATA_SIZE 22

#define TX_BUFFER_SIZE HEADER_DATA_SIZE + 2

#define ASSERT_CONCAT_(a, b) a##b
#define ASSERT_CONCAT(a, b) ASSERT_CONCAT_(a, b)
#define ct_assert(e) enum { ASSERT_CONCAT(assert_line_, __LINE__) = 1/(!!(e)) }

ct_assert(sizeof(Header)==24);

#endif