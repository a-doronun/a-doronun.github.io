# Мониторинг ASIC

Веб-интерфейс и система сбора телеметрии для удалённого мониторинга ASIC-майнеров в реальном времени. Проект построен по бессерверной архитектуре: локальный опросник на базе **ESP** собирает метрики с устройств в локальной сети и публикует их в облачный MQTT-брокер **EMQX Serverless**, а статический дашборд на **GitHub Pages** отображает состояние парка оборудования и позволяет отправлять команды управления без собственного бэкенд-сервера.

> **Статус проекта:** активная разработка (MVP). Реализованы сбор и отображение телеметрии в реальном времени, контроль устаревания данных и перезагрузка майнеров из веб-интерфейса.

## Архитектура системы

```mermaid
flowchart LR
    subgraph LocalNetwork [Локальная сеть объекта]
        ASIC1[Antminer S21<br/>stats.cgi / pools.cgi / warning.cgi]
        ASIC2[ElphaPex DG1+<br/>stats.cgi / pools.cgi / warning.cgi]
        ESP[Контроллер ESP<br/>HTTP-опрос и парсинг]
        ASIC1 <--> ESP
        ASIC2 <--> ESP
    end

    ESP -->|"MQTT over TLS<br/>fleet/{esp_id}/telemetry (retained)"| EMQX[EMQX Serverless<br/>MQTT Broker]
    EMQX -->|"MQTT over WebSockets<br/>fleet/+/telemetry"| UI[Веб-дашборд<br/>GitHub Pages / JS]
    UI -->|"fleet/{esp_id}/cmd (retained)"| EMQX
    EMQX -->|"fleet/{esp_id}/cmd"| ESP
```

## Возможности

* **Сбор и нормализация метрик (ESP):**
  * опрос CGI-эндпоинтов майнеров (`stats.cgi`, `pools.cgi`, `warning.cgi`) с HTTP Digest Auth, кэшированием параметров авторизации и повторной попыткой при `401`;
  * неблокирующий пошаговый опрос нескольких майнеров с таймаутами HTTP-запросов; при сбоях — экспоненциальная задержка (backoff) до 120 с и сохранение последнего успешного снимка телеметрии;
  * синхронизация времени по SNTP и публикация Unix-времени (`ts`, UTC) в телеметрии;
  * публикация телеметрии в retained-сообщении MQTT;
  * приём retained-команд из MQTT: проверка срока действия, дублей и целевого IP, перезагрузка майнера через `reboot.cgi` с защитой от повторных срабатываний, очистка retained-команды после обработки.
* **Мониторинг в реальном времени (сайт):**
  * подключение к EMQX по MQTT over WebSockets (WSS); параметры брокера вводятся в браузере и хранятся в `localStorage`;
  * группировка оборудования по контроллерам/локациям, отображение количества майнеров онлайн;
  * определение офлайн-статуса по свежести телеметрии (180 с); для retained-пакетов свежесть проверяется по `ts` из payload; при потере связи показываются последние известные данные с пометкой;
  * детализация по каждому майнеру: модель, IP, воркер, аптайм, хешрейт, температуры и состояние хэш-плат, предупреждения, пулы (URL, статус, принятые/отклонённые шары);
  * перезагрузка майнера из интерфейса: подтверждение, защита от повторного клика, уведомления (toast) о результате отправки;
  * светлая и тёмная тема с сохранением выбора в `localStorage`.

## Конфигурация

Параметры прошивки (Wi-Fi, MQTT-брокер, `ESP_ID`, локация, интервал опроса, доступы к ASIC) задаются в локальном файле `firmware/src/config.h`. Шаблон с заглушками — `firmware/src/config.h.example`; реальный `config.h` добавлен в `.gitignore` и не попадает в репозиторий. Список майнеров (IP и модели) сейчас задаётся в массиве `miners[]` в `firmware/src/main.cpp`.

В дальнейшем настройку конфигурации планируется выполнять непосредственно на самом ESP (например, через собственный веб-интерфейс), а не прописывать значения заранее в коде.

## Быстрый старт

### Прошивка

1. Установите [PlatformIO](https://platformio.org/) (CLI или расширение для VS Code).
2. Скопируйте `firmware/src/config.h.example` в `firmware/src/config.h` и укажите свои значения: Wi-Fi, параметры EMQX (`MQTT_HOST`, `MQTT_USER`, `MQTT_PASS`), `ESP_ID`, `LOCATION_NAME`, доступы к веб-интерфейсу майнеров.
3. При необходимости поправьте список майнеров (IP и модели) в `firmware/src/main.cpp`.
4. Соберите и прошейте контроллер из папки `firmware`:

```bash
pio run
pio run -t upload
pio device monitor
```

### Сайт

Сборка не требуется: сайт состоит из статических `index.html` и `app.js`.

* **Локальный запуск:** из корня репозитория выполните `python -m http.server 8000` и откройте `http://localhost:8000` (подойдёт и простое открытие `index.html` в браузере).
* **Публикация:** push в ветку `main` автоматически обновляет сайт на GitHub Pages.
* **Подключение:** откройте сайт, введите хост брокера EMQX (без `wss://` и порта), логин и пароль. ESP и сайт должны использовать один и тот же брокер.

## MQTT-протокол

| Топик | Направление | Retained | Назначение |
| --- | --- | --- | --- |
| `fleet/<esp_id>/telemetry` | ESP → сайт | да | телеметрия контроллера и майнеров |
| `fleet/<esp_id>/cmd` | сайт → ESP | да, очищается ESP после обработки | команды управления |

Телеметрия (`fleet/<esp_id>/telemetry`):

```json
{
  "esp_id": "esp_example",
  "location": "Локация",
  "ts": 1766400000,
  "miners": [
    {
      "ip": "192.168.1.100",
      "model": "Antminer S21",
      "online": true,
      "hashrate": 200.5,
      "unit": "TH/s",
      "uptime": 86400,
      "worker": "worker1",
      "pool_alert": false,
      "warn": "",
      "boards": [{ "h": 100.2, "t": 65 }],
      "pools": [
        { "url": "stratum+tcp://pool.example:3333", "st": "Alive", "acc": 100, "rej": 1 }
      ]
    }
  ]
}
```

`ts` — Unix-время (UTC, секунды), добавляется после успешной синхронизации SNTP. Отдельный топик статуса/LWT не используется: контроллер считается онлайн, если последняя телеметрия моложе 180 с; для retained-пакета свежесть определяется по `ts`.

Команда (`fleet/<esp_id>/cmd`):

```json
{
  "id": "a1b2c3d4e5f60718",
  "ip": "192.168.1.100",
  "cmd": "reboot",
  "ts": 1766400000
}
```

Сейчас поддерживается команда `reboot`. ESP проверяет `id` (защита от дублей), `ts` (срок действия 120 с) и наличие IP в списке майнеров, выполняет перезагрузку с паузой не менее 180 с для одного майнера и очищает retained-сообщение. Команда, отправленная с сайта, выполняется при следующем подключении ESP к брокеру (в пределах интервала опроса).

## Стек технологий

* **Embedded / IoT:** C++ (Arduino framework, PlatformIO), HTTP-клиент с Digest Auth, MQTT (PubSubClient), JSON (ArduinoJson), SNTP. Код рассчитан на платформы ESP8266/ESP32 и не привязан к конкретной плате: текущая конфигурация сборки — `d1_mini` (ESP8266), для другой ESP-платы достаточно адаптировать `platformio.ini` (и при необходимости платформенные заголовки).
* **Брокер и хостинг:** EMQX Serverless (MQTT over TLS, MQTT over WebSockets), GitHub Pages.
* **Frontend:** HTML5, CSS3 (Bootstrap 5), vanilla JavaScript, MQTT.js, WebSocket, `localStorage`; без сборщика — `index.html` + `app.js`.

---

## Overview (English)

**ASIC Monitoring Dashboard** is a lightweight telemetry system for real-time monitoring of ASIC miners. An edge **ESP** controller polls local miner CGI endpoints (`stats.cgi`, `pools.cgi`, `warning.cgi`) via HTTP Digest Auth and publishes retained JSON telemetry to an **EMQX Serverless** MQTT broker over TLS. A static dashboard hosted on **GitHub Pages** (`index.html` + `app.js`, no build step) subscribes over MQTT/WebSockets, displays live board metrics, pool shares and hardware warnings, detects offline controllers by telemetry freshness, and can send retained reboot commands back to the ESP. Firmware tracks up to three pools and supports Antminer S21 and ElphaPex DG1+; it targets ESP8266/ESP32 platforms with PlatformIO and is not tied to a specific board.

Configuration secrets are kept out of the repository: firmware credentials live in a local, git-ignored `config.h` (template: `config.h.example`), while broker credentials are entered in the browser and stored in `localStorage`. On-device configuration of the ESP is planned for the future.
