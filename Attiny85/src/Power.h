#ifndef _WATERIUS_POWER_h
#define _WATERIUS_POWER_h

#include <Arduino.h>

//Выключение ADC сохраняет ~230uAF.
#define adc_disable() (ADCSRA &= ~(1 << ADEN)) // disable ADC
#define adc_enable() (ADCSRA |= (1 << ADEN))   // re-enable ADC

/*
    Включение питания ESP через power_pin: HIGH у Классика, LOW у Ватериуса-2.
    Класс нужен для измерения времени подачи питания.
    Из-за нехватки pin на Attiny85 мы сажаем кнопку на линию i2c.
*/
struct ESPPowerPin
{
    explicit ESPPowerPin(const uint8_t);

    //Пин подачи питания на ESP
    uint8_t power_pin;

    //Время включения ESP или последнего продления (extend_wake_up)
    unsigned long wake_up_timestamp;

    /*
    Время подачи питания на ESP. Отдельно от wake_up_timestamp, который
    сдвигает extend_wake_up() на каждое действие пользователя в портале:
    тот показывает время последнего действия, а не включения.
    */
    unsigned long power_on_timestamp;

    //Подать или снять питание с ESP
    void power(const bool);

    //Прошло ли больше msec времени с момента wake_up_timestamp
    bool elapsed(const unsigned long msec);

    //Подано ли питание на ESP дольше msec
    bool powered_longer_than(const unsigned long msec);

    // Продлить время включения
    void extend_wake_up();
};

// Измеряем напряжение питания Attiny85
uint16_t readVcc();

#endif
