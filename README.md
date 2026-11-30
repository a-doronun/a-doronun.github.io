# Мониторинг ASIC — дашборд телеметрии майнинг-оборудования

Веб-интерфейс и система сбора телеметрии для удалённого мониторинга ASIC-майнеров (**Antminer S21**, **ElphaPex DG1+**) в реальном времени. Проект построен по бессерверной архитектуре: локальный опросник на базе **ESP** собирает метрики с устройств в локальной сети и публикует их в облачный MQTT-брокер **EMQX Serverless**, а статический SPA-дашборд на **GitHub Pages** отображает состояние парка оборудования без собственного бэкенд-сервера.

> **Статус проекта:** активная разработка (MVP). Базовый сбор телеметрии и веб-интерфейс реализованы, ведётся доработка обработки статусов отключения и исторической аналитики.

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

    ESP -->|MQTT over TLS<br/>fleet/telemetry| EMQX[EMQX Serverless<br/>MQTT Broker]
    EMQX <-->|MQTT over WebSockets| UI[Веб-дашборд<br/>GitHub Pages / JS]
    EMQX -.->|Webhook в разработке| DB[(Supabase<br/>История и статистика)]
```

## Текущий функционал

* **Сбор и нормализация метрик (ESP):** периодический опрос встроенных CGI-эндпоинтов майнеров (`stats.cgi`, `pools.cgi`, `warning.cgi`), унификация форматов данных для разных моделей и публикация JSON-пакетов в топики MQTT.
* **Мониторинг в реальном времени:**
  * Группировка оборудования по локациям с цветовой индикацией количества устройств онлайн.
  * Детализация по каждому майнеру: имя воркера, аптайм, состояние хеш-плат по линиям, температурные показатели и предупреждения.
  * Детальная статистика по всем трём пулам (URL, воркер, количество принятых и отклонённых шар — Accepted / Rejected).
* **Клиентское хранение настроек:** сохранение параметров подключения к брокеру EMQX и пользовательских настроек в `localStorage` браузера без передачи секретов в репозиторий.

## Стек технологий

* **Embedded / IoT:** C++ (ESP8266 / ESP32), HTTP Client, MQTT, JSON
* **Брокер и облако:** EMQX Serverless (MQTT / WSS), GitHub Pages, Supabase (планируется для хранения временных рядов)
* **Frontend:** HTML5, CSS3 (Bootstrap), JavaScript, MQTT.js, WebSockets

## Дорожная карта (в разработке)

- [ ] Корректная обработка статусов офлайн-устройств и механизм Last Will and Testament (LWT) / retained-сообщений в EMQX.
- [ ] Интеграция EMQX Webhooks с **Supabase (PostgreSQL)** для записи исторических графиков хешрейта и температуры.
- [ ] Агрегация суточной статистики и уведомления об ошибках хеш-плат или отвале пулов.

---

## Overview (English)

**ASIC Monitoring Dashboard** is a lightweight telemetry system for real-time monitoring of ASIC miners (**Antminer S21**, **ElphaPex DG1+**). An edge **ESP** controller polls local miner CGI endpoints (`stats.cgi`, `pools.cgi`, `warning.cgi`) and publishes normalized JSON telemetry to an **EMQX Serverless** MQTT broker. A static single-page dashboard hosted on **GitHub Pages** subscribes via MQTT over WebSockets to display live board metrics, pool shares, and hardware warnings, with **Supabase** webhook integration planned for historical analytics.
