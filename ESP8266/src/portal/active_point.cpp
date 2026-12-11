
#include "ESPAsyncTCP.h"
#include "ESPAsyncWebServer.h"
#include "WebHandlerImpl.h"
#include <IPAddress.h>
#include <DNSServer.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include "AsyncJson.h"
#include "setup.h"
#include "Logging.h"
#include "log_capture.h"
#include "master_i2c.h"
#include "utils.h"
#include "config.h"
#include "wifi_helpers.h"
#include "core/wifi.h"
#include "core/input.h"
#include "core/portal_watchdog.h"
#include "core/alarm.h"
#include "resources.h"
#include "ha/resources.h"
#include "active_point_api.h"
#include "active_point.h"

bool exit_portal_flag = false;
bool start_connect_flag = false;
bool factory_reset_flag = false;
wl_status_t wifi_connect_status = WL_DISCONNECTED;

const String localIPURL = "http://192.168.4.1";

FSInfo fs_info;

extern AttinyData data;
extern AttinyData runtime_data;
extern MasterI2C masterI2C;
extern Settings sett;
extern CalculatedData cdata;

/*
Момент последнего кормления сторожевого таймера, то есть последнего действия
пользователя. Пишется из обработчиков сервера, читается в цикле портала -
поэтому volatile.
*/
static volatile uint32_t portal_watchdog_feed_ms = 0;

/*
Пользователь что-то сделал: открыл страницу или сохранил форму.

Питание снимает attiny, поэтому окно продлевается с двух сторон: командой
'E' у attiny и своим таймером у ЕСП. Опрос /api/status сюда намеренно не
входит - страница опрашивает вход сама, и открытая вкладка держала бы
устройство включённым без всякого участия человека (#305).
*/
void feed_portal_watchdog()
{
    portal_watchdog_feed_ms = millis();
    masterI2C.extendWakeUp();
}

/*
Сколько секунд порталу осталось жить. Сторожевой таймер намеренно не кормит:
наблюдение за окном не должно его продлевать, как и опрос состояния (#305).
*/
static void get_api_portal_time(AsyncWebServerRequest *request)
{
    const uint32_t now = millis();

    char body[32];
    snprintf(body, sizeof(body), "{\"idle_left\":%lu}",
             (unsigned long)portal_idle_seconds_left(now, portal_watchdog_feed_ms));

    request->send(200, F("application/json"), body);
}

/*
Журнал портала (core/log_ring.h) потоком: копия в String заняла бы ещё
столько же памяти. Отдаётся текстом, не файлом: окно портала в телефоне
может не сохранять файлы, а текст покажет. Имя файла задаёт кнопка в logs.html.
С ?networks за журналом идёт /ssid.txt: поддержке нужны оба, а кнопка на экране одна.
*/
static void get_api_log(AsyncWebServerRequest *request)
{
    LOG_INFO(F("GET ") << request->url());

    if (!log_capture().buf)
    {
        request->send(200, F("text/plain; charset=utf-8"), F("Журнал не ведётся: не хватило памяти\r\n"));
        return;
    }

    uint32_t pos = log_ring_oldest(log_capture());
    const uint32_t end = log_capture().written;

    File networks;
    if (request->hasParam(F("networks")))
    {
        networks = LittleFS.open("/ssid.txt", "r");
    }

    AsyncWebServerResponse *response = request->beginChunkedResponse(
        F("text/plain; charset=utf-8"),
        [pos, end, networks](uint8_t *buffer, size_t max_len, size_t) mutable -> size_t
        {
            const size_t len = log_ring_read(log_capture(), pos, end, buffer, max_len);
            return len ? len : networks.read(buffer, max_len);
        });

    request->send(response);
}

/*
Страница портала. Переход по страницам и есть та активность, ради которой
задумано продление, поэтому все html идут через одну функцию: обработчик,
отдающий страницу мимо неё, молча перестал бы продлевать таймер.
*/
static void send_page(AsyncWebServerRequest *request, const char *path, AwsTemplateProcessor processor)
{
    feed_portal_watchdog();
    request->send(LittleFS, path, F("text/html"), false, processor);
}

String template_bool(const uint8_t value)
{
    if (value > 0)
    {
        return String(F("'value=\"1\" checked"));
    }
    return String();
}

/*
Атрибут disabled для поля, которое настроить нельзя. Ноль значит "выключено
и потому недоступно", отсюда обратная логика по сравнению с template_bool.
*/
String template_disabled(const uint8_t enabled)
{
    if (enabled > 0)
    {
        return String();
    }
    return String(FPSTR(ATTR_DISABLED));
}

/*
Класс состояния входа для блока канала. Единственное место, где ядро
встречается с вёрсткой: имена классов разбирает style.css.
*/
String alarm_state_class(const AlarmInputState state)
{
    switch (state)
    {
        case ALARM_INPUT_NO_FACTOR: return String(FPSTR(CLASS_NO_FACTOR));
        case ALARM_INPUT_NO_ATTINY: return String(FPSTR(CLASS_NO_ATTINY));
        case ALARM_INPUT_NO_INPUT: return String(FPSTR(CLASS_NO_INPUT));
        default: return String();
    }
}

/*
 * Т.к. https://github.com/me-no-dev/ESPAsyncWebServer/issues/1249
 */
String replace_value(const String &var)
{
    if (var.indexOf('%') < 0)
        return var;
    String out(var);
    out.replace(F("%"), F("%%"));
    return out;
}

String get_counter_img(const uint8_t input, const uint8_t name, const uint8_t ctype)
{
    if (ctype == CounterType::ELECTRONIC)
    {
        switch (input)
        {
            case 0: return F("meter-electro-0.png");
            case 1: return F("meter-electro-1.png");
        }
    }
    else if (name == CounterName::WATER_HOT)
    {
        switch (input)
        {
            case 0: return F("meter-hot-0.png");
            case 1: return F("meter-hot-1.png");
        }
    }
    else if (name == CounterName::GAS)
    {
        switch (input)
        {
            case 0: return F("meter-gas-0.png");
            case 1: return F("meter-gas-1.png");
        }
    }
    // Остальное - холодная вода
    switch (input)
    {
        case 0: 
            return F("meter-cold-0.png");
        case 1: 
        default:
            return F("meter-cold-1.png");
    }
}

String valid_counter_type(const uint8_t ctype)
{
    if (counter_type_supported(ctype, runtime_data.version))
        return String(ctype);

    return String(CounterType::NAMUR);
}

String processor0(const String &var)
{
    return processor_main(var, 0);
}

String processor1(const String &var)
{
    return processor_main(var, 1);
}

String processor(const String &var)
{
    return processor_main(var);
}

/**
 *  Функция возвращающая текстовое значение параметра по его имени. 
 *  Используется для отрисовки статических html страниц portal по ключевым словам %keyword% 
 */
String processor_main(const String &var, const uint8_t input)
{   
    if (var == FPSTR(PARAM_VERSION))
        return String(runtime_data.version);

    else if (var == FPSTR(PARAM_VERSION_ESP))
        return FIRMWARE_VERSION;

    else if (var == FPSTR(PARAM_WATERIUS_HOST))
        return replace_value(sett.waterius_host);
    else if (var == FPSTR(PARAM_WATERIUS_EMAIL))
    {
        if (!strstr(sett.waterius_email, "@waterius.ru"))
            return replace_value(sett.waterius_email);
    }
    else if (var == FPSTR(PARAM_HTTP_URL))
        return replace_value(sett.http_url);

    else if (var == FPSTR(PARAM_MQTT_HOST))
        return replace_value(sett.mqtt_host);
    else if (var == FPSTR(PARAM_MQTT_PORT))
        return String(sett.mqtt_port);
    else if (var == FPSTR(PARAM_MQTT_LOGIN))
        return replace_value(sett.mqtt_login);
    else if (var == FPSTR(PARAM_MQTT_PASSWORD))
        return sett.mqtt_password[0] ? FPSTR(PARAM_ASTERICS) : String();
        
    else if (var == FPSTR(PARAM_MQTT_TOPIC))
        return replace_value(sett.mqtt_topic);

    // на вебстраницах входа
    else if (var == FPSTR(PARAM_INPUT))
        return String(input);
        
    else if (var == FPSTR(PARAM_CHANNEL_START))
    {
        switch (input)
        {
            case 0: return String(sett.channel0_start);
            case 1: return String(sett.channel1_start);
        }
    }
    else if (var == FPSTR(PARAM_SERIAL))
    {
        switch (input)
        {
            case 0: return replace_value(sett.serial0);
            case 1: return replace_value(sett.serial1);
        }
    }

    else if (var == FPSTR(PARAM_COUNTER_NAME))
    {
        switch (input)
        {
            case 0: return String(sett.counter0_name);
            case 1: return String(sett.counter1_name);
        }
    }

    else if (var == FPSTR(PARAM_COUNTER0_NAME))
    {
        return String(sett.counter0_name);
    }

    else if (var == FPSTR(PARAM_COUNTER1_NAME))
    {
        return String(sett.counter1_name);
    }

    /*
    Пороги тревог (#202). Страница одна на оба входа, поэтому параметры
    именные, а не по номеру входа.
    */
    else if (var == FPSTR(PARAM_ALARM_VOL0))
        return String(sett.alarm_vol0);
    else if (var == FPSTR(PARAM_ALARM_VOL1))
        return String(sett.alarm_vol1);
    else if (var == FPSTR(PARAM_ALARM_RATE0))
        return String(sett.alarm_rate0);
    else if (var == FPSTR(PARAM_ALARM_RATE1))
        return String(sett.alarm_rate1);
    else if (var == FPSTR(PARAM_ALARM_HOURS0))
        return String(sett.alarm_hours0);
    else if (var == FPSTR(PARAM_ALARM_HOURS1))
        return String(sett.alarm_hours1);
    else if (var == FPSTR(PARAM_ALARM_STOP0))
        return String(sett.alarm_stop0);
    else if (var == FPSTR(PARAM_ALARM_STOP1))
        return String(sett.alarm_stop1);
    else if (var == FPSTR(PARAM_VACATION))
        return template_bool(sett.vacation);

    else if (var == FPSTR(PARAM_CONFIRM_WATERIUS))
        return template_bool(sett.alarm_confirm & CONFIRM_WATERIUS);
    else if (var == FPSTR(PARAM_CONFIRM_HTTP))
        return template_bool(sett.alarm_confirm & CONFIRM_HTTP);
    else if (var == FPSTR(PARAM_CONFIRM_MQTT))
        return template_bool(sett.alarm_confirm & CONFIRM_MQTT);

    /*
    Выключенного отправителя показываем неактивным: требование к нему всё
    равно снимается (core/alarm.h:alarm_delivered), и живая галочка обещала бы
    то, чего не будет. Подпись гасит CSS по input:disabled.
    */
    else if (var == FPSTR(PARAM_ACK_OFF_WATERIUS))
        return template_disabled(sett.waterius_on);
    else if (var == FPSTR(PARAM_ACK_OFF_HTTP))
        return template_disabled(sett.http_on);
    else if (var == FPSTR(PARAM_ACK_OFF_MQTT))
        return template_disabled(sett.mqtt_on);

    /*
    Состояние входа одним классом. Решает прошивка, а не страница: только она
    знает версию attiny и вес импульса, а страница, разбиравшая это сама,
    успевала показать поля и гасила их уже на onload.
    */
    /*
    Блок снятия виден только когда есть что снимать: кнопка без тревоги
    выглядит как настройка, которую надо понять.
    */
    else if (var == FPSTR(PARAM_ALARM_RAISED))
    {
        const uint8_t raised = alarm_bits(runtime_data.attiny_flags, INPUT0_RED, runtime_data.version) |
                               alarm_bits(runtime_data.attiny_flags, INPUT1_BLUE, runtime_data.version);
        return raised ? String() : String(FPSTR(CLASS_HIDDEN));
    }

    else if (var == FPSTR(PARAM_ALARM_STATE0))
        return alarm_state_class(alarm_input_state(runtime_data.counter_type0, sett.factor0,
                                                   runtime_data.version));
    else if (var == FPSTR(PARAM_ALARM_STATE1))
        return alarm_state_class(alarm_input_state(runtime_data.counter_type1, sett.factor1,
                                                   runtime_data.version));

    /*
    Поля порогов без веса импульса: видно, но тронуть нельзя - настройка,
    которая ничего не делает, хуже её отсутствия.
    */
    else if (var == FPSTR(PARAM_THRESHOLDS_OFF0))
        return template_disabled(alarm_input_state(runtime_data.counter_type0, sett.factor0,
                                                   runtime_data.version) != ALARM_INPUT_NO_FACTOR);
    else if (var == FPSTR(PARAM_THRESHOLDS_OFF1))
        return template_disabled(alarm_input_state(runtime_data.counter_type1, sett.factor1,
                                                   runtime_data.version) != ALARM_INPUT_NO_FACTOR);

    // Остановку считает attiny: на старой поле ничего бы не делало
    else if (var == FPSTR(PARAM_STOP_HIDDEN))
        return runtime_data.version < ATTINY_VER_STOP ? String(FPSTR(CLASS_HIDDEN)) : String();

    // Тип, которого attiny не знает, страница не предлагает: strings.js убирает такие пункты
    else if (var == FPSTR(PARAM_LEAK_OFF))
        return template_disabled(counter_type_supported(CounterType::LEAKAGE, runtime_data.version));

    else if (var == FPSTR(PARAM_COUNTER_IMG))
    {
        switch (input)
        {
            case 0: return get_counter_img(0, sett.counter0_name, runtime_data.counter_type0);
            case 1: return get_counter_img(1, sett.counter1_name, runtime_data.counter_type1);
        }
    }

    else if (var == FPSTR(PARAM_COUNTER_TYPE))
    {
        switch (input)
        {
            case 0: return valid_counter_type(runtime_data.counter_type0);
            case 1: return valid_counter_type(runtime_data.counter_type1);
        }
    }

    else if (var == FPSTR(PARAM_COUNTER0_TYPE))
    {
        return valid_counter_type(runtime_data.counter_type0);
    }

    else if (var == FPSTR(PARAM_COUNTER1_TYPE))
    {
        return valid_counter_type(runtime_data.counter_type1);
    }

    else if (var == FPSTR(PARAM_FACTOR))
    {
        switch (input)
        {
            case 0: return String(sett.factor0); //sett.factor0 == AS_COLD_CHANNEL ? F("10") : String(sett.factor0);
            case 1: return String(sett.factor1); //sett.factor1 == AUTO_IMPULSE_FACTOR ? F("10") : String(sett.factor1);
        }
    }


    else if (var == FPSTR(PARAM_IP))
        return IPAddress(sett.ip).toString();
    else if (var == FPSTR(PARAM_GATEWAY))
        return IPAddress(sett.gateway).toString();
    else if (var == FPSTR(PARAM_MASK))
        return IPAddress(sett.mask).toString();
    else if (var == FPSTR(PARAM_MAC_ADDRESS))
        return WiFi.macAddress();

    else if (var == FPSTR(s_period_min))
        return String(sett.wakeup_per_min);
    
    else if (var == FPSTR(PARAM_PLACE))
        return String(sett.place);
    
    else if (var == FPSTR(PARAM_COMPANY))
        return String(sett.company);

    else if (var == FPSTR(PARAM_MQTT_AUTO_DISCOVERY))
        return template_bool(sett.mqtt_auto_discovery);
    else if (var == FPSTR(PARAM_MQTT_RETAIN))
        return template_bool(sett.mqtt_retain);
    else if (var == FPSTR(PARAM_MQTT_DISCOVERY_TOPIC))
        return replace_value(sett.mqtt_discovery_topic);

    else if (var == FPSTR(PARAM_SEND_ON_CONSUMPTION))
        return template_bool(sett.send_on_consumption);

    else if (var == FPSTR(PARAM_NTP_SERVER))
        return String(sett.ntp_server);

    else if (var == FPSTR(PARAM_SSID))
        return replace_value(sett.wifi_ssid);
    else if (var == FPSTR(PARAM_PASSWORD))
        return sett.wifi_password[0] ? FPSTR(PARAM_ASTERICS) : String();

    else if (var == FPSTR(PARAM_WIFI_PHY_MODE))
        return String(sett.wifi_phy_mode);

    else if (var == FPSTR(PARAM_WATERIUS_ON))
        return template_bool(sett.waterius_on);
    else if (var == FPSTR(PARAM_HTTP_ON))
        return template_bool(sett.http_on);
    else if (var == FPSTR(PARAM_MQTT_ON))
        return template_bool(sett.mqtt_on);
    else if (var == FPSTR(PARAM_DHCP_OFF))
        return template_bool(sett.dhcp_off);

    //
    else if (var == FPSTR(PARAM_BUILD_DATE_TIME))
        return String(__DATE__) + String(" ") + String(__TIME__);
    else if (var == FPSTR(PARAM_FS_SIZE))
        return String(fs_info.totalBytes);
    else if (var == FPSTR(PARAM_FS_FREE))
        return String(fs_info.totalBytes - fs_info.usedBytes);
    else if (var == FPSTR(PARAM_WIFI_CONNECT_STATUS))
    {   
        switch (wifi_connect_status)
        {   
            case WL_NO_SSID_AVAIL:
            case WL_CONNECT_FAILED:
            case WL_CONNECTION_LOST:
                return String(F("8")); //S_WL_CONNECTION_LOST: что может помочь и ссылка на журнал, текст в strings.js
            case WL_WRONG_PASSWORD:
                return String(F("9")); //S_WL_WRONG_PASSWORD "Ошибка подключения: Некорректный пароль";
            case WL_IDLE_STATUS:
                return String(F("10")); //S_WL_IDLE_STATUS "Ошибка подключения: Код 0";
            case WL_DISCONNECTED:
                return String(F("11")); //S_WL_DISCONNECTED "Ошибка подключения: Отключен";
            case WL_NO_SHIELD:
                return String(F("12")); //S_WL_NO_SHIELD "Ошибка подключения: Код 255";
            case WL_SCAN_COMPLETED:
                return String(F("13")); //S_WL_SCAN_COMPLETED "Ошибка подключения: Код 2";
            case WL_CONNECTED:
                break;
        }
    }    

    return String();
}

void onNotFound(AsyncWebServerRequest *request)
{
    LOG_INFO(F("onNotFound ") << request->host() << request->url());
    request->send(404);
};

void onRedirectIP(AsyncWebServerRequest *request)
{
    LOG_INFO(F("redirect  ") << request->host() << request->url());
    request->redirect(localIPURL);
}

void on_root(AsyncWebServerRequest *request)
{
    LOG_REQUEST(F("on_root GET ") << request->url());

    LOG_INFO(F("WIFI: wifi_connect_status=") << wifi_connect_status);

    if (sett.factor1 == AUTO_IMPULSE_FACTOR)
    {
        if (wifi_connect_status == WL_CONNECT_FAILED || wifi_connect_status == WL_CONNECTION_LOST || wifi_connect_status == WL_WRONG_PASSWORD)
        {
            LOG_INFO(F("> captive_portal_error.html"));
            send_page(request, "/captive_portal_error.html", processor);
        }
        else if (wifi_connect_status == WL_CONNECTED)
        {
            LOG_INFO(F("> captive_portal_connected.html"));
            send_page(request, "/captive_portal_connected.html", nullptr);
        }   
        else 
        {
            // Первая настройка
            LOG_INFO(F("> captive_portal_start.html"));
            send_page(request, "/captive_portal_start.html", nullptr);
        }
    }
    else
    {
        LOG_INFO(F("> captive_portal.html"));
        send_page(request, "/captive_portal.html", nullptr);
    }
}

void start_active_point(Settings &sett, CalculatedData &cdata)
{
    if (!log_capture_begin(LOG_CAPTURE_SIZE))
    {
        LOG_ERROR(F("LOG: no memory for portal journal"));
    }

    if (!LittleFS.begin())
    {
        LOG_INFO(F("FS: Mounting LittleFS error"));
        return;
    }
    LOG_INFO(F("FS: LittleFS mounted"));
    
    LittleFS.info(fs_info);

    LOG_INFO(F("FS: ") << fs_info.totalBytes << F(" bytes, size"));
    LOG_INFO(F("FS: ") << fs_info.totalBytes - fs_info.usedBytes << F(" bytes, used"));

    // Если настройки есть в конфиге то присваиваем их
    if (sett.wifi_ssid[0])
    {
        LOG_INFO(F("Apply SSID:") << String(sett.wifi_ssid) << F(" from config"));
        struct station_config conf;
        conf.bssid_set = 0;
        memcpy(conf.ssid, sett.wifi_ssid, sizeof(conf.ssid));
        if (sett.wifi_password[0])
        {
            memcpy(conf.password, sett.wifi_password, sizeof(conf.password));
            LOG_INFO(F("Apply password from config"));
        }
        else
        {
            conf.password[0] = 0;
            LOG_INFO(F("No password in config"));
        }
        wifi_station_set_config(&conf);
    }
    else
    {
        LOG_INFO(F("No SSID saved in config"));
    }

    wifi_set_mode(WIFI_AP_STA);


    // Канал роутера, к которому подключимся, должен совпадать с каналом точки
    // доступа ЕСП: одно радио на оба режима. Поэтому берём канал из настроек —
    // его сохраняет портал при выборе сети и wifi_connect после подключения.
    // https://bbs.espressif.com/viewtopic.php?t=324
    //
    // ap_channel страхует от нуля: он лежит в настройках после неудачного
    // коннекта и после смены сети, а SDK принимает только 1..13.
    // TODO добавить пароль для интерфейса
    const uint8_t channel = ap_channel(sett.wifi_channel);

    if (!WiFi.softAP(get_ap_name(), "", channel, 0, 4))
    {
        LOG_ERROR(F("AP started failed"));
        return;
    }

    delay(500);

    LOG_INFO(F("AP started on channel=") << channel << F(" , ssid=") << get_ap_name());
    LOG_INFO(F("IP: ") << WiFi.softAPIP());

    LOG_INFO(F("Start DNS server"));
    DNSServer *dns = new DNSServer();
    dns->start(53, "*", WiFi.softAPIP());

    LOG_INFO(F("DNS server started"));

    LOG_INFO(F("Start HTTP server"));
    AsyncWebServer *server = new AsyncWebServer(80);

    server->onNotFound(onNotFound);

    // Главная страница
    server->on("/", HTTP_GET, on_root).setFilter(ON_AP_FILTER);

    // CaptivePortal
    // https://github.com/CDFER/Captive-Portal-ESP32/blob/main/src/main.cpp#L50C11-L50C25

    //======================== Webserver ========================
    // WARNING IOS (and maybe macos) WILL NOT POP UP IF IT CONTAINS THE WORD "Success" https://www.esp8266.com/viewtopic.php?f=34&t=4398
    // SAFARI (IOS) IS STUPID, G-ZIPPED FILES CAN'T END IN .GZ https://github.com/homieiot/homie-esp8266/issues/476 this is fixed by the webserver serve static function.
    // SAFARI (IOS) there is a 128KB limit to the size of the HTML. The HTML can reference external resources/images that bring the total over 128KB
    // SAFARI (IOS) popup browser has some severe limitations (javascript disabled, cookies disabled)

    // Required
    server->on("/connecttest.txt", [](AsyncWebServerRequest *request)
               {
                   LOG_INFO(request->url());
                   request->redirect("http://logout.net");
               });                       // windows 11 captive portal workaround
    server->on("/wpad.dat", onNotFound); // Honestly don't understand what this is but a 404 stops win 10 keep calling this repeatedly and panicking the esp32 :)

    // Background responses: Probably not all are Required, but some are. Others might speed things up?
    // A Tier (commonly used by modern systems)
    server->on("/generate_204", onRedirectIP);        // android captive portal redirect
    server->on("/redirect", onRedirectIP);            // microsoft redirect
    server->on("/hotspot-detect.html", onRedirectIP); // apple call home
    server->on("/canonical.html", onRedirectIP);      // firefox captive portal call home
    server->on("/success.txt", onRedirectIP);         // firefox captive portal call home
    server->on("/ncsi.txt", onRedirectIP);            // windows call home
    server->on("/fwlink", HTTP_GET, on_root);          // Microsoft captive portal. 

    // TODO добавить .setLastModified( и  https://github.com/GyverLibs/buildTime/releases/tag/1.0
    server->serveStatic("/images/", LittleFS, "/images/").setCacheControl("max-age=600");
    server->serveStatic("/static/", LittleFS, "/static/").setCacheControl("max-age=600");

    // Об устройстве
    server->on("/about.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/about.html", processor); });

    server->on("/favicon.ico", HTTP_GET, [](AsyncWebServerRequest *request)
               { request->send(LittleFS, "/favicon.ico", F("image/x-icon")); });

    // Captive portal
    // Он отобразится через / on_root, но кажется кнопки "назад" поведут в эти хэндлеры
    server->on("/captive_portal.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/captive_portal.html", nullptr); });

    server->on("/captive_portal_start.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/captive_portal_start.html", nullptr); });

    server->on("/captive_portal_error.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/captive_portal_error.html", processor); });

    server->on("/captive_portal_connected.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/captive_portal_connected.html", nullptr); });

    // Завершение настройки (wizard)
    server->on("/finish.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/finish.html", processor); });

    // Нужно, т.к. при первой настройке будет captive_portal_start.html и надо дать возможность открыть Главное меню
    server->on("/index.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/index.html", processor); });

    server->on("/logs.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/logs.html", processor); });

    // Сброс к заводским настройкам
    server->on("/reset.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/reset.html", processor); });

    // Настройка счётчика

    // красный
    server->on("/input/0/setup.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/input_setup.html", processor0); });
    // синий
    server->on("/input/1/setup.html", HTTP_GET, [](AsyncWebServerRequest *request)  
               { send_page(request, "/input_setup.html", processor1); });

    // Детектирование счётчика (только Холодная и Горячая вода)
    server->on("/input/0/detect.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/input_detect.html", processor0); });
    server->on("/input/1/detect.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/input_detect.html", processor1); });

    server->on("/input/0/input_electro_detect.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/input_electro_detect.html", processor0); });
    server->on("/input/1/input_electro_detect.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/input_electro_detect.html", processor1); });

    // Параметры счётчика
    server->on("/input/0/settings.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/input_settings.html", processor0); });
    server->on("/input/1/settings.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/input_settings.html", processor1); });
               
    server->on("/input/0/input_electro_settings.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/input_electro_settings.html", processor0); });
    server->on("/input/1/input_electro_settings.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/input_electro_settings.html", processor1); });

    // Отправка показаний
    server->on("/setup_send.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/setup_send.html", processor); });

    // Тревоги: одна страница на оба входа (#202)
    server->on("/alarms.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/alarms.html", processor); });

    // Первая настройка
    server->on("/start.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/start.html", processor); });

    // Процесс подключения к Wi-fi
    server->on("/wifi_connect.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/wifi_connect.html", processor); });

    // Список Wi-Fi сетей
    server->on("/wifi_list.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/wifi_list.html", processor); });

    // Ввод пароля от Wi-Fi сети
    server->on("/wifi_password.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/wifi_password.html", processor); });

    // Настройки Wi-Fi, NTP
    server->on("/wifi_settings.html", HTTP_GET, [](AsyncWebServerRequest *request)
               { send_page(request, "/wifi_settings.html", processor); });

    // Файл характеристик всех найденных Wi-Fi сетей
    server->on("/ssid.txt", HTTP_GET, [](AsyncWebServerRequest *request) 
               { request->send(LittleFS, "/ssid.txt", F("text/plain")); });

    /*API*/
    server->on("/api/networks", HTTP_GET, get_api_networks);                       // Список Wi-Fi сетей (из wifi_list.html)
    server->on("/api/save_connect", HTTP_POST, post_api_save_connect);             // Сохраняем настройки Wi-Fi + redirect: /api/start_connect
    server->on("/api/start_connect", HTTP_GET, get_api_start_connect);             // Поднимаем флаг старта подключения и redirect в wifi_connect.html
    server->on("/api/connect_status", HTTP_GET, get_api_connect_status);           // Статус подключения (из wifi_connect.html)
    server->on("/api/save", HTTP_POST, post_api_save);                             // Сохраняем настройки
    server->on("/api/save_alarms", HTTP_POST, post_api_save_alarms);               // Сохраняем пороги тревог (#202)
    server->on("/api/save_input_type", HTTP_POST, post_api_save_input_type);       // Сохраняем тип счётчика и переносим на страницу настройки
    server->on("/api/main_status", HTTP_GET, get_api_main_status);                 // Информационные сообщения на главной странице
    server->on("/api/status/0", HTTP_GET, get_api_status_0);                       // Статус 0-го входа (красный, ГВС)  (common.js: getStatus, getImpulses)
    server->on("/api/status/1", HTTP_GET, get_api_status_1);                       // Статус 1-го входа (синий, ХВС)  (common.js: getStatus, getImpulses)
    server->on("/api/portal_time", HTTP_GET, get_api_portal_time);                 // Сколько осталось до закрытия портала (#305)
    server->on("/api/log", HTTP_GET, get_api_log);                                 // Журнал портала (logs.html)
    server->on("/api/turnoff", HTTP_GET, get_api_turnoff);                         // Выйти из режима настройки
    server->on("/api/reset", HTTP_POST, post_api_reset);                           // Сброс к заводским настройкам

    server->begin();

    LOG_INFO(F("HTTP server started"));

    // Начинаем сканирование Wi-Fi сетей
    LOG_INFO(F("Start scan Wi-Fi networks"));
    WiFi.scanNetworks(true);

    /*
    Оба момента 32-битные: millis() в uint16_t обрезался до 65 секунд, и
    условие выхода считало ерунду - спасало только то, что портал успевает
    стартовать в первую минуту после включения.
    */
    portal_watchdog_feed_ms = millis();

    while (!exit_portal_flag && !portal_watchdog_fired(millis(), portal_watchdog_feed_ms))
    {
        dns->processNextRequest();
        yield();

        if (start_connect_flag)
        {
            WiFi.scanDelete();  // free scan resources before connecting to reduce WiFi SDK heap pressure
            wifi_connect(sett, WIFI_AP_STA);
            wifi_connect_status = WiFi.status();
            start_connect_flag = false;
        }
        if (factory_reset_flag)
        {
            factory_reset(sett);
        }
    }

    if (!exit_portal_flag)
    {
        LOG_ERROR(F("Portal is idle, no user activity"));
    }

    LOG_INFO(F("Shutdown HTTP and DNS servers"));

    server->end();
    dns->stop();
    delete server;
    delete dns;

    sett.setup_time = millis();
    sett.setup_finished_counter++;
};
