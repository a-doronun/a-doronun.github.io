#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <time.h>

#include "config.h"
#include "miner.h"

MinerInfo miners[] = {
    { .model = S21, .ip = IPAddress(192, 168, 1, 45) },
    { .model = DG1, .ip = IPAddress(192, 168, 1, 46) }
};
constexpr size_t MINER_COUNT = sizeof(miners) / sizeof(miners[0]);

WiFiClientSecure tlsClient;
PubSubClient mqtt(tlsClient);

unsigned long lastPollMs = 0;
unsigned long lastWifiLogMs = 0;

bool pollActive = false;
size_t pollMinerIdx = 0;
PollStep pollStep = STEP_STATS;

constexpr uint32_t CMD_TTL_S = 120;
constexpr int64_t CMD_FUTURE_SKEW_S = 60;
constexpr unsigned long CMD_WAIT_MS = 2000;
constexpr size_t CMD_ID_MAX = 40;

enum class PendingCmdType : uint8_t {
    NONE = 0,
    REBOOT,
    SET_POOLS
};

struct PendingCommand {
    PendingCmdType type = PendingCmdType::NONE;
    size_t minerIdx = 0;
    bool rebootAfter = false;
    uint8_t poolCount = 0;
    PoolChange poolChanges[MAX_POOL_CHANGES];
    char id[CMD_ID_MAX] = "";
};

PendingCommand pendingCmd;
char lastCmdId[CMD_ID_MAX] = "";
bool cmdMessageSeen = false;
bool cmdClearRetained = false;

/**
 * @brief Разбирает и валидирует параметры команды set_pools.
 *
 * Проверяет массив pools (1..3 элемента с уникальными index 0..2 и непустыми url)
 * и обязательный boolean reboot. При ошибке возвращает false.
 *
 * @param doc JSON-документ команды.
 * @param out Структура для сохранения изменений и флага перезагрузки.
 * @return true если payload корректен.
 */
bool parseSetPools(JsonDocument& doc, PendingCommand& out) {
    JsonVariant poolsVar = doc["pools"];
    if (!poolsVar.is<JsonArray>()) {
        Serial.println("Cmd 'set_pools' invalid: pools must be an array");
        return false;
    }
    JsonArray pools = poolsVar.as<JsonArray>();
    const size_t count = pools.size();
    if (count < 1 || count > MAX_POOL_CHANGES) {
        Serial.printf("Cmd 'set_pools' invalid: pool count %u (expected 1..%u)\n",
                      (unsigned)count, (unsigned)MAX_POOL_CHANGES);
        return false;
    }

    JsonVariant rebootVar = doc["reboot"];
    if (!rebootVar.is<bool>()) {
        Serial.println("Cmd 'set_pools' invalid: reboot must be boolean");
        return false;
    }

    bool seen[MAX_POOL_CHANGES] = {};
    for (size_t i = 0; i < count; i++) {
        JsonVariant entryVar = pools[i];
        if (!entryVar.is<JsonObject>()) {
            Serial.printf("Cmd 'set_pools' invalid: pool[%u] is not object\n", (unsigned)i);
            return false;
        }
        JsonObject entry = entryVar.as<JsonObject>();

        JsonVariant indexVar = entry["index"];
        JsonVariant urlVar = entry["url"];
        if (!indexVar.is<int>() || !urlVar.is<const char*>()) {
            Serial.printf("Cmd 'set_pools' invalid: pool[%u] needs index and url\n", (unsigned)i);
            return false;
        }

        const int index = indexVar.as<int>();
        const char* url = urlVar.as<const char*>();
        if (index < 0 || index >= MAX_POOL_CHANGES) {
            Serial.printf("Cmd 'set_pools' invalid: index %d out of range\n", index);
            return false;
        }
        if (seen[index]) {
            Serial.printf("Cmd 'set_pools' invalid: duplicate index %d\n", index);
            return false;
        }
        if (!url || url[0] == '\0') {
            Serial.println("Cmd 'set_pools' invalid: empty url");
            return false;
        }
        if (strlen(url) >= POOL_URL_MAX) {
            Serial.printf("Cmd 'set_pools' invalid: url too long (%u)\n", (unsigned)strlen(url));
            return false;
        }

        seen[index] = true;
        out.poolChanges[i].index = static_cast<uint8_t>(index);
        strlcpy(out.poolChanges[i].url, url, sizeof(out.poolChanges[i].url));
    }

    out.poolCount = static_cast<uint8_t>(count);
    out.rebootAfter = rebootVar.as<bool>();
    return true;
}

/**
 * @brief Обрабатывает входящее MQTT-сообщение с командой из TOPIC_CMD.
 *
 * Поддерживает retained-команды reboot и set_pools. Проверяет id, ts (не старше
 * CMD_TTL_S и не из будущего дальше CMD_FUTURE_SKEW_S), ip и поля команды.
 * Пустое сообщение (очистка retained-слота) игнорируется. При несинхронизированном
 * времени SNTP команда не выполняется и retained не очищается до следующего цикла.
 * Сама команда не выполняется здесь: она сохраняется в pendingCmd для
 * executePendingCommand().
 *
 * @param topic Топик сообщения.
 * @param payload Данные сообщения.
 * @param length Длина данных.
 */
void onMqttMessage(char* topic, byte* payload, unsigned int length) {
    if (strcmp(topic, TOPIC_CMD) != 0) return;

    if (length == 0) return;

    cmdMessageSeen = true;
    cmdClearRetained = true;
    pendingCmd.type = PendingCmdType::NONE;

    JsonDocument doc;
    if (deserializeJson(doc, payload, length)) {
        Serial.println("Cmd ignored: invalid JSON");
        return;
    }

    const char* id = doc["id"] | "";
    const char* targetIpStr = doc["ip"] | "";
    const char* cmd = doc["cmd"] | "";
    const int64_t ts = doc["ts"] | (int64_t)0;

    if (!id[0] || !targetIpStr[0] || !cmd[0] || ts <= 0) {
        Serial.println("Cmd ignored: missing fields");
        return;
    }
    if (strlen(id) >= sizeof(lastCmdId)) {
        Serial.println("Cmd ignored: id too long");
        return;
    }

    const time_t now = time(nullptr);
    if (now <= 1700000000) {
        Serial.println("Cmd ignored: time not synced (retry next cycle)");
        cmdClearRetained = false;
        return;
    }

    if (strcmp(id, lastCmdId) == 0) {
        Serial.println("Cmd ignored: duplicate id");
        return;
    }

    const int64_t age = static_cast<int64_t>(now) - ts;
    if (age > static_cast<int64_t>(CMD_TTL_S) || age < -CMD_FUTURE_SKEW_S) {
        Serial.printf("Cmd ignored: stale/future ts (age=%lld s)\n", (long long)age);
        return;
    }

    IPAddress targetIp;
    if (!targetIp.fromString(targetIpStr)) {
        Serial.println("Cmd ignored: bad ip");
        return;
    }

    for (size_t i = 0; i < MINER_COUNT; i++) {
        if (miners[i].ip == targetIp) {
            pendingCmd.minerIdx = i;
            if (strcmp(cmd, "reboot") == 0) {
                pendingCmd.type = PendingCmdType::REBOOT;
            } else if (strcmp(cmd, "set_pools") == 0) {
                if (!parseSetPools(doc, pendingCmd)) {
                    pendingCmd.type = PendingCmdType::NONE;
                    return;
                }
                pendingCmd.type = PendingCmdType::SET_POOLS;
            } else {
                Serial.printf("Cmd ignored: unknown cmd '%s'\n", cmd);
                return;
            }
            strlcpy(pendingCmd.id, id, sizeof(pendingCmd.id));
            Serial.printf("Cmd accepted: '%s' on %s (id=%s, age=%llds)\n",
                          cmd, targetIpStr, id, (long long)age);
            return;
        }
    }
    Serial.printf("Cmd ignored: unknown ip %s\n", targetIpStr);
}

/**
 * @brief Выполняет ранее принятую команду вне MQTT-callback.
 *
 * Для reboot вызывает sendMinerCommand(). Для set_pools применяет изменения
 * пулов и при успехе и флаге rebootAfter перезагружает майнер с учётом cooldown.
 */
void executePendingCommand() {
    if (pendingCmd.type == PendingCmdType::NONE) return;

    MinerInfo& miner = miners[pendingCmd.minerIdx];
    strlcpy(lastCmdId, pendingCmd.id, sizeof(lastCmdId));

    if (pendingCmd.type == PendingCmdType::REBOOT) {
        Serial.printf("Executing 'reboot' on %s (id=%s)\n",
                      miner.ip.toString().c_str(), pendingCmd.id);
        const bool ok = sendMinerCommand(miner, "reboot");
        Serial.printf("Command 'reboot' on %s: %s\n",
                      miner.ip.toString().c_str(), ok ? "OK" : "FAIL");
    } else if (pendingCmd.type == PendingCmdType::SET_POOLS) {
        Serial.printf("Executing 'set_pools' on %s (id=%s, changes=%u, reboot=%s)\n",
                      miner.ip.toString().c_str(), pendingCmd.id,
                      (unsigned)pendingCmd.poolCount,
                      pendingCmd.rebootAfter ? "yes" : "no");
        const bool applied = applyPoolChanges(miner, pendingCmd.poolChanges, pendingCmd.poolCount);
        if (!applied) {
            Serial.printf("Command 'set_pools' on %s: FAIL\n", miner.ip.toString().c_str());
        } else if (pendingCmd.rebootAfter) {
            Serial.println("Set pools: rebooting miner");
            const bool rebootOk = sendMinerCommand(miner, "reboot");
            Serial.printf("Command 'set_pools' on %s: applied, reboot %s\n",
                          miner.ip.toString().c_str(), rebootOk ? "OK" : "FAIL");
        } else {
            Serial.printf("Command 'set_pools' on %s: OK (no reboot)\n",
                          miner.ip.toString().c_str());
        }
    }

    pendingCmd.type = PendingCmdType::NONE;
}

/**
 * @brief Ожидает retained-команду после подключения к брокеру и выполняет её.
 *
 * Крутит mqtt.loop() до CMD_WAIT_MS или обрыва соединения. Принятую retained-команду
 * очищает пустым retained-сообщением до выполнения HTTP-команды, чтобы не затереть
 * новую команду, пришедшую во время долгого запроса к майнеру, а затем выполняет её.
 */
void handlePendingCommand() {
    pendingCmd.type = PendingCmdType::NONE;
    cmdMessageSeen = false;
    cmdClearRetained = false;

    const unsigned long start = millis();
    while (!cmdMessageSeen && mqtt.connected() && (millis() - start < CMD_WAIT_MS)) {
        mqtt.loop();
        delay(10);
        yield();
    }

    if (cmdClearRetained && mqtt.connected()) {
        static const uint8_t empty = 0;
        const bool cleared = mqtt.publish(TOPIC_CMD, &empty, 0, true);
        Serial.printf("Cmd retained cleared: %s\n", cleared ? "OK" : "FAIL");
    }

    executePendingCommand();
}

enum class PublishResult : uint8_t {
    OK = 0,
    LOCAL_ERROR,
    TRANSPORT_ERROR
};

/**
 * @brief Формирует и публикует retained-телеметрию в TOPIC_TELEMETRY.
 *
 * Поле ts добавляется только после успешной SNTP-синхронизации.
 *
 * @return PublishResult::OK при успешной публикации; PublishResult::LOCAL_ERROR
 * при переполнении JSON-документа/буфера или нехватке MQTT-буфера;
 * PublishResult::TRANSPORT_ERROR при ошибке отправки в MQTT/TLS.
 */
PublishResult publishTelemetry() {
    JsonDocument doc;
    doc["esp_id"] = ESP_ID;
    doc["location"] = LOCATION_NAME;

    const time_t now = time(nullptr);
    if (now > 1700000000) {
        doc["ts"] = static_cast<uint32_t>(now);
    }

    JsonArray arr = doc["miners"].to<JsonArray>();
    for (size_t i = 0; i < MINER_COUNT; i++) {
        JsonObject m = arr.add<JsonObject>();
        m["ip"] = miners[i].ip.toString();
        m["model"] = miners[i].model;
        m["online"] = miners[i].online;
        m["hashrate"] = round(miners[i].hashrate * 100.0) / 100.0;
        m["unit"] = (strcmp(miners[i].model, DG1) == 0) ? "MH/s" : "TH/s";
        m["uptime"] = miners[i].uptime;
        m["worker"] = miners[i].worker;
        m["pool_alert"] = miners[i].poolAlert;
        m["warn"] = miners[i].warning;

        JsonArray boards = m["boards"].to<JsonArray>();
        for (uint8_t b = 0; b < miners[i].boardCount; b++) {
            JsonObject bo = boards.add<JsonObject>();
            bo["h"] = round(miners[i].boards[b].hashrate * 100.0) / 100.0;
            bo["t"] = round(miners[i].boards[b].temperature * 10.0) / 10.0;
        }

        JsonArray pools = m["pools"].to<JsonArray>();
        for (uint8_t p = 0; p < miners[i].poolCount; p++) {
            JsonObject po = pools.add<JsonObject>();
            po["url"] = miners[i].pools[p].url;
            po["st"] = miners[i].pools[p].status;
            po["acc"] = miners[i].pools[p].accepted;
            po["rej"] = miners[i].pools[p].rejected;
        }
    }

    if (doc.overflowed()) {
        Serial.println("Telemetry JsonDocument overflow (OOM)!");
        return PublishResult::LOCAL_ERROR;
    }

    static char payload[2560];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0 || len >= sizeof(payload)) {
        Serial.println("Telemetry JSON overflow!");
        return PublishResult::LOCAL_ERROR;
    }

    const size_t mqttPacketLen = MQTT_MAX_HEADER_SIZE + 2 + strlen(TOPIC_TELEMETRY) + len;
    if (mqttPacketLen > mqtt.getBufferSize()) {
        Serial.printf("Telemetry MQTT packet too large: %u bytes (buffer %u)\n",
                      (unsigned)mqttPacketLen, (unsigned)mqtt.getBufferSize());
        return PublishResult::LOCAL_ERROR;
    }

    const bool ok = mqtt.publish(TOPIC_TELEMETRY, (const uint8_t*)payload, len, true);
    Serial.printf("Publish telemetry (%u bytes): %s\n", (unsigned)len, ok ? "OK" : "FAIL");
    return ok ? PublishResult::OK : PublishResult::TRANSPORT_ERROR;
}

/**
 * @brief Подключается к MQTT-брокеру и подписывается на TOPIC_CMD.
 *
 * @return true при успешном подключении.
 */
bool reconnectMqtt() {
    String clientId = String(ESP_ID) + "_" + String(ESP.getChipId(), HEX);

    if (mqtt.connect(clientId.c_str(), MQTT_USER, MQTT_PASS)) {
        Serial.println("MQTT connected");
        if (!mqtt.subscribe(TOPIC_CMD)) {
            Serial.println("MQTT subscribe TOPIC_CMD failed");
        }
        return true;
    }
    Serial.printf("MQTT connect failed, rc=%d\n", mqtt.state());
    tlsClient.stop();
    return false;
}

/**
 * @brief Инициализирует Serial, Wi-Fi, SNTP и MQTT-клиент.
 *
 * Включает авто-переподключение Wi-Fi и увеличивает RX-буфер TLS под длинные
 * команды set_pools.
 */
void setup() {
    Serial.begin(115200);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.hostname(ESP_ID);
    WiFi.begin(WIFI_SSID, WIFI_PASS);

    while (WiFi.status() != WL_CONNECTED) {
        delay(250);
        Serial.print(".");
    }
    Serial.printf("\nWi-Fi connected, IP: %s\n", WiFi.localIP().toString().c_str());

    configTime(0, 0, "pool.ntp.org", "time.google.com");

    tlsClient.setBufferSizes(1024, 2560);
    tlsClient.setInsecure();

    mqtt.setServer(MQTT_HOST, MQTT_PORT);
    mqtt.setBufferSize(2560);
    mqtt.setCallback(onMqttMessage);
    mqtt.setKeepAlive(60);
    mqtt.setSocketTimeout(30);
}

/**
 * @brief Основной цикл: опрос майнеров, публикация телеметрии и команды.
 *
 * При отсутствии Wi-Fi сбрасывает текущий цикл опроса и ждёт восстановления
 * соединения, не накапливая ложные ошибки майнеров.
 */
void loop() {
    if (WiFi.status() != WL_CONNECTED) {
        pollActive = false;
        pollMinerIdx = 0;
        pollStep = STEP_STATS;
        unsigned long now = millis();
        if (lastWifiLogMs == 0 || now - lastWifiLogMs >= 5000) {
            lastWifiLogMs = now;
            Serial.println("Wi-Fi disconnected, waiting for reconnect...");
        }
        delay(100);
        yield();
        return;
    }

    unsigned long now = millis();
    if (!pollActive) {
        if (lastPollMs == 0 || now - lastPollMs >= POLL_INTERVAL_MS) {
            lastPollMs = now;
            pollActive = true;
            pollMinerIdx = 0;
            pollStep = STEP_STATS;
        }
    } else {
        if (pollMinerStep(miners[pollMinerIdx], pollStep)) {
            pollMinerIdx++;
            pollStep = STEP_STATS;
            if (pollMinerIdx >= MINER_COUNT) {
                pollActive = false;
                if (reconnectMqtt()) {
                    const PublishResult publishResult = publishTelemetry();
                    if (publishResult != PublishResult::TRANSPORT_ERROR) {
                        handlePendingCommand();
                        if (mqtt.connected()) {
                            mqtt.disconnect();
                        }
                    }
                    tlsClient.stop();
                }
            }
        }
        yield();
    }
}
