#include "miner.h"
#include "config.h"
#include <ESP8266WiFi.h>
#include <ArduinoJson.h>
#include <Hash.h>
#include <strings.h>

static constexpr uint16_t HTTP_TIMEOUT_MS = 1000;
static constexpr uint16_t REBOOT_TIMEOUT_MS = 5000;
static constexpr uint16_t SET_CONF_TIMEOUT_MS = 5000;
static constexpr unsigned long MAX_BACKOFF_MS = 120000UL;
static constexpr size_t MAX_HTTP_BODY_BYTES = 8192;

/**
 * @brief Проверяет, начинается ли строка с указанного префикса без учёта регистра.
 *
 * @param str Проверяемая строка.
 * @param prefix Префикс.
 * @return true если строка начинается с префикса.
 */
static bool startsWithIgnoreCase(const String& str, const char* prefix) {
    const size_t prefixLen = strlen(prefix);
    if (str.length() < prefixLen) return false;
    return strncasecmp(str.c_str(), prefix, prefixLen) == 0;
}

/**
 * @brief Проверяет, содержит ли строка подстроку без учёта регистра.
 *
 * @param haystack Проверяемая строка.
 * @param needle Искомая подстрока.
 * @return true если подстрока найдена.
 */
static bool containsIgnoreCase(const String& haystack, const char* needle) {
    const size_t needleLen = strlen(needle);
    if (needleLen == 0) return true;
    if (haystack.length() < needleLen) return false;
    const char* h = haystack.c_str();
    const size_t maxPos = haystack.length() - needleLen;
    for (size_t i = 0; i <= maxPos; i++) {
        if (strncasecmp(h + i, needle, needleLen) == 0) return true;
    }
    return false;
}

/**
 * @brief Очищает данные хэш-плат майнера.
 *
 * @param miner Состояние майнера.
 */
static void clearBoards(MinerInfo& miner) {
    miner.boardCount = 0;
    for (auto& board : miner.boards) {
        board = BoardInfo{};
    }
}

/**
 * @brief Сбрасывает данные пулов, воркера и флаг poolAlert.
 *
 * @param miner Состояние майнера.
 */
static void resetPools(MinerInfo& miner) {
    miner.poolCount = 0;
    miner.poolAlert = false;
    miner.worker[0] = '\0';
    for (auto& pool : miner.pools) {
        pool = PoolInfo{};
    }
}

/**
 * @brief Сбрасывает кэш Digest-авторизации.
 *
 * @param cache Кэш Digest-параметров.
 */
static void invalidateDigest(DigestCache& cache) {
    cache.valid = false;
    cache.realm[0] = '\0';
    cache.nonce[0] = '\0';
    cache.qop[0] = '\0';
    cache.nc = 1;
}

/**
 * @brief Помечает майнер офлайн, сохраняя последний успешный снимок телеметрии.
 *
 * @param miner Состояние майнера.
 */
static void markOffline(MinerInfo& miner) {
    miner.online = false;
    invalidateDigest(miner.digest);
}

/**
 * @brief Увеличивает счётчик ошибок и рассчитывает backoff до следующего опроса.
 *
 * @param miner Состояние майнера.
 */
static void recordFailure(MinerInfo& miner) {
    if (miner.failCount < 3) {
        miner.failCount++;
    }
    unsigned long nextDelay = static_cast<unsigned long>(POLL_INTERVAL_MS) << miner.failCount;
    miner.backoffMs = (nextDelay > MAX_BACKOFF_MS) ? MAX_BACKOFF_MS : nextDelay;
    miner.lastFailMs = millis();
}

/**
 * @brief Возвращает MD5-хэш строки в hex-виде.
 *
 * @param text Исходная строка.
 * @return MD5-хэш в виде 32 hex-символов.
 */
static String md5Hex(const String& text) {
    MD5Builder md5;
    md5.begin();
    md5.add(text);
    md5.calculate();
    return md5.toString();
}

/**
 * @brief Извлекает значение параметра key из заголовка WWW-Authenticate.
 *
 * @param header Значение заголовка.
 * @param key Имя параметра (realm, nonce, qop).
 * @return Значение параметра или пустая строка.
 */
static String getDigestParam(const String& header, const String& key) {
    String pattern = key + "=\"";
    int start = header.indexOf(pattern);
    if (start == -1) return "";
    start += pattern.length();
    int end = header.indexOf('"', start);
    return (end == -1) ? "" : header.substring(start, end);
}

/**
 * @brief Выбирает поддерживаемый qop из списка значений через запятую.
 *
 * @param qop Строка qop из WWW-Authenticate.
 * @return "auth", если он поддерживается, иначе исходная строка.
 */
static String pickAuthQop(const String& qop) {
    int start = 0;
    while (start < (int)qop.length()) {
        int comma = qop.indexOf(',', start);
        if (comma == -1) comma = qop.length();
        String token = qop.substring(start, comma);
        token.trim();
        if (token == "auth") return "auth";
        start = comma + 1;
    }
    return qop;
}

/**
 * @brief Формирует заголовок Authorization для HTTP Digest.
 *
 * Использует qop=auth, qop=auth-int (с MD5-хэшем тела запроса) или RFC 2069,
 * если сервер не прислал qop.
 *
 * @param method HTTP-метод (GET или POST).
 * @param uri Запрашиваемый URI.
 * @param requestBody Тело запроса для qop=auth-int или nullptr.
 * @param cache Кэш Digest-параметров; увеличивает nc при использовании qop.
 * @return Значение заголовка Authorization.
 */
static String buildDigestHeader(const char* method, const char* uri,
                                const String* requestBody, DigestCache& cache) {
    String ha1 = md5Hex(String(MINER_USER) + ":" + String(cache.realm) + ":" + String(MINER_PASS));
    String ha2;
    if (strcmp(cache.qop, "auth-int") == 0) {
        const String entityHash = (requestBody && !requestBody->isEmpty())
                                      ? md5Hex(*requestBody)
                                      : String("d41d8cd98f00b204e9800998ecf8427e");
        ha2 = md5Hex(String(method) + ":" + String(uri) + ":" + entityHash);
    } else {
        ha2 = md5Hex(String(method) + ":" + String(uri));
    }

    if (cache.qop[0] != '\0') {
        char cnonce[17];
        snprintf(cnonce, sizeof(cnonce), "%08lx%08lx", random(), random());
        char ncHex[9];
        snprintf(ncHex, sizeof(ncHex), "%08x", cache.nc++);

        String resp = md5Hex(ha1 + ":" + String(cache.nonce) + ":" + String(ncHex) + ":" +
                             String(cnonce) + ":" + String(cache.qop) + ":" + ha2);

        return "Digest username=\"" MINER_USER "\", realm=\"" + String(cache.realm) +
               "\", nonce=\"" + String(cache.nonce) + "\", uri=\"" + String(uri) +
               "\", response=\"" + resp + "\", qop=" + String(cache.qop) +
               ", nc=" + String(ncHex) + ", cnonce=\"" + String(cnonce) + "\"";
    }

    String resp = md5Hex(ha1 + ":" + String(cache.nonce) + ":" + ha2);
    return "Digest username=\"" MINER_USER "\", realm=\"" + String(cache.realm) +
           "\", nonce=\"" + String(cache.nonce) + "\", uri=\"" + String(uri) +
           "\", response=\"" + resp + "\"";
}

/**
 * @brief Отправляет HTTP-запрос к веб-интерфейсу майнера.
 *
 * Тело POST дозаписывается в сокет частями с контролем таймаута. При ошибке
 * подключения или записи разрывает соединение.
 *
 * @param client Сетевой клиент.
 * @param ip IP-адрес майнера.
 * @param method HTTP-метод.
 * @param uri Запрашиваемый URI.
 * @param authHeader Заголовок Authorization или nullptr.
 * @param jsonBody Тело JSON для POST или nullptr для GET.
 * @param timeoutMs Таймаут сокета.
 * @return false если не удалось подключиться или отправить тело.
 */
static bool sendHttpRequest(WiFiClient& client, IPAddress ip, const char* method, const char* uri,
                            const String* authHeader, const String* jsonBody, uint16_t timeoutMs) {
    client.setTimeout(timeoutMs);
    if (!client.connect(ip, 80)) return false;

    client.printf("%s %s HTTP/1.1\r\nHost: %s\r\n", method, uri, ip.toString().c_str());
    if (authHeader && !authHeader->isEmpty()) {
        client.printf("Authorization: %s\r\n", authHeader->c_str());
    }
    if (jsonBody) {
        client.printf("Content-Type: application/json\r\nContent-Length: %u\r\n",
                      (unsigned)jsonBody->length());
    }
    client.print("Connection: close\r\n\r\n");

    if (jsonBody && jsonBody->length() > 0) {
        const size_t total = jsonBody->length();
        const uint8_t* ptr = reinterpret_cast<const uint8_t*>(jsonBody->c_str());
        size_t sent = 0;
        const unsigned long writeStart = millis();
        while (sent < total) {
            const size_t n = client.write(ptr + sent, total - sent);
            if (n > 0) {
                sent += n;
            } else {
                if (!client.connected() || (millis() - writeStart >= timeoutMs)) {
                    client.stop();
                    return false;
                }
                delay(1);
            }
            yield();
        }
    }
    return true;
}

/**
 * @brief Читает HTTP-тело без chunked-кодировки.
 *
 * При наличии Content-Length читает ровно указанное число байт, иначе — до
 * закрытия соединения. Контролирует таймаут простоя, лимит MAX_HTTP_BODY_BYTES
 * и обнаруживает обрыв тела.
 *
 * @param client Сетевой клиент.
 * @param contentLength Значение Content-Length или отрицательное, если заголовок отсутствует.
 * @param outBody Тело ответа.
 * @param timeoutMs Таймаут простоя при чтении.
 * @return true если тело прочитано успешно.
 */
static bool readPlainBody(WiFiClient& client, int32_t contentLength, String& outBody, uint16_t timeoutMs) {
    outBody = "";
    if (contentLength == 0) return true;
    if (contentLength > static_cast<int32_t>(MAX_HTTP_BODY_BYTES)) {
        Serial.printf("HTTP body too large: %ld\n", (long)contentLength);
        return false;
    }

    outBody.reserve((contentLength > 0) ? static_cast<size_t>(contentLength) : 1024);

    char buf[256];
    unsigned long lastDataMs = millis();

    while (true) {
        int avail = client.available();
        if (avail > 0) {
            size_t toRead = static_cast<size_t>(avail);
            if (toRead > sizeof(buf) - 1) toRead = sizeof(buf) - 1;
            if (contentLength > 0) {
                const size_t remaining = static_cast<size_t>(contentLength) - outBody.length();
                if (toRead > remaining) toRead = remaining;
            }
            if (outBody.length() + toRead > MAX_HTTP_BODY_BYTES) {
                Serial.println("HTTP body exceeded limit");
                return false;
            }

            const int readNow = client.read(reinterpret_cast<uint8_t*>(buf), toRead);
            if (readNow > 0) {
                buf[readNow] = '\0';
                if (!outBody.concat(buf)) {
                    Serial.println("HTTP body OOM");
                    return false;
                }
                lastDataMs = millis();
                if (contentLength > 0 && outBody.length() >= static_cast<size_t>(contentLength)) {
                    return true;
                }
            }
        } else {
            if (!client.connected()) {
                if (client.available() > 0) continue;
                if (contentLength > 0 && outBody.length() < static_cast<size_t>(contentLength)) {
                    Serial.printf("HTTP truncated body: %u/%ld\n",
                                  (unsigned)outBody.length(), (long)contentLength);
                    return false;
                }
                return true;
            }
            if (millis() - lastDataMs >= timeoutMs) {
                Serial.println("HTTP body read timeout");
                return false;
            }
            delay(1);
        }
        yield();
    }
}

/**
 * @brief Читает HTTP-тело в chunked-кодировке.
 *
 * Отбрасывает chunk-extensions, ограничивает суммарный размер
 * MAX_HTTP_BODY_BYTES, контролирует таймаут простоя и проверяет полное
 * дочитывание каждого чанка.
 *
 * @param client Сетевой клиент.
 * @param outBody Тело ответа.
 * @param timeoutMs Таймаут простоя при чтении.
 * @return true если тело прочитано успешно.
 */
static bool readChunkedBody(WiFiClient& client, String& outBody, uint16_t timeoutMs) {
    outBody = "";
    outBody.reserve(2048);

    uint8_t emptyLines = 0;
    while (true) {
        String sizeLine = client.readStringUntil('\n');
        if (sizeLine.isEmpty()) {
            Serial.println("HTTP chunked timeout/EOF on size line");
            return false;
        }
        sizeLine.trim();
        if (sizeLine.isEmpty()) {
            if (++emptyLines > 2) return false;
            continue;
        }
        emptyLines = 0;

        const int semi = sizeLine.indexOf(';');
        if (semi != -1) {
            sizeLine.remove(semi);
            sizeLine.trim();
        }

        char* endPtr = nullptr;
        const unsigned long chunkLen = strtoul(sizeLine.c_str(), &endPtr, 16);
        if (endPtr == sizeLine.c_str() || *endPtr != '\0') {
            Serial.printf("HTTP invalid chunk size: '%s'\n", sizeLine.c_str());
            return false;
        }

        if (chunkLen == 0) {
            return true;
        }

        if (chunkLen > MAX_HTTP_BODY_BYTES || outBody.length() + chunkLen > MAX_HTTP_BODY_BYTES) {
            Serial.println("HTTP chunked body exceeded limit");
            return false;
        }

        char buf[256];
        size_t remaining = static_cast<size_t>(chunkLen);
        unsigned long lastDataMs = millis();

        while (remaining > 0) {
            int avail = client.available();
            if (avail > 0) {
                size_t toRead = static_cast<size_t>(avail);
                if (toRead > sizeof(buf) - 1) toRead = sizeof(buf) - 1;
                if (toRead > remaining) toRead = remaining;

                const int readNow = client.read(reinterpret_cast<uint8_t*>(buf), toRead);
                if (readNow > 0) {
                    buf[readNow] = '\0';
                    if (!outBody.concat(buf)) {
                        Serial.println("HTTP chunked body OOM");
                        return false;
                    }
                    remaining -= static_cast<size_t>(readNow);
                    lastDataMs = millis();
                }
            } else {
                if (!client.connected()) {
                    if (client.available() > 0) continue;
                    Serial.printf("HTTP chunked truncated (%u bytes left)\n", (unsigned)remaining);
                    return false;
                }
                if (millis() - lastDataMs >= timeoutMs) {
                    Serial.println("HTTP chunked read timeout");
                    return false;
                }
                delay(1);
            }
            yield();
        }

        client.readStringUntil('\n');
    }
}

/**
 * @brief Выполняет HTTP-запрос с Digest-авторизацией.
 *
 * При наличии кэшированного nonce отправляет Authorization сразу. При ответе 401
 * обновляет Digest-параметры и повторяет запрос с тем же телом. Заголовки
 * разбираются без учёта регистра; тело читается с контролем Content-Length,
 * chunked-кодировки, таймаута и лимита MAX_HTTP_BODY_BYTES.
 *
 * @param miner Состояние майнера (используется и обновляется Digest-кэш).
 * @param method HTTP-метод.
 * @param uri Запрашиваемый URI.
 * @param requestBody Тело запроса или nullptr.
 * @param outBody Тело ответа.
 * @param timeoutMs Таймаут сокета.
 * @return true если получен HTTP 200 и тело прочитано успешно.
 */
static bool httpDigestRequest(MinerInfo& miner, const char* method, const char* uri,
                              const String* requestBody, String& outBody, uint16_t timeoutMs) {
    WiFiClient client;
    String auth;

    if (miner.digest.valid) {
        auth = buildDigestHeader(method, uri, requestBody, miner.digest);
        if (!sendHttpRequest(client, miner.ip, method, uri, &auth, requestBody, timeoutMs)) {
            return false;
        }
    } else {
        if (!sendHttpRequest(client, miner.ip, method, uri, nullptr, requestBody, timeoutMs)) {
            return false;
        }
    }

    String statusLine = client.readStringUntil('\n');

    if (statusLine.startsWith("HTTP/1.1 401") || statusLine.startsWith("HTTP/1.0 401")) {
        String wwwAuth = "";
        while (client.connected() || client.available()) {
            String line = client.readStringUntil('\n');
            if (line == "\r" || line.length() == 0) break;
            if (startsWithIgnoreCase(line, "WWW-Authenticate:")) {
                wwwAuth = line.substring(17);
                wwwAuth.trim();
            }
        }
        client.stop();

        String realm = getDigestParam(wwwAuth, "realm");
        String nonce = getDigestParam(wwwAuth, "nonce");
        String qop   = getDigestParam(wwwAuth, "qop");
        if (realm.isEmpty() || nonce.isEmpty()) {
            invalidateDigest(miner.digest);
            return false;
        }

        qop = pickAuthQop(qop);

        strlcpy(miner.digest.realm, realm.c_str(), sizeof(miner.digest.realm));
        strlcpy(miner.digest.nonce, nonce.c_str(), sizeof(miner.digest.nonce));
        strlcpy(miner.digest.qop, qop.c_str(), sizeof(miner.digest.qop));
        miner.digest.nc = 1;
        miner.digest.valid = true;

        auth = buildDigestHeader(method, uri, requestBody, miner.digest);
        if (!sendHttpRequest(client, miner.ip, method, uri, &auth, requestBody, timeoutMs)) {
            return false;
        }
        statusLine = client.readStringUntil('\n');
    }

    if (!statusLine.startsWith("HTTP/1.1 200") && !statusLine.startsWith("HTTP/1.0 200")) {
        if (statusLine.startsWith("HTTP/1.1 401") || statusLine.startsWith("HTTP/1.0 401")) {
            invalidateDigest(miner.digest);
        }
        client.stop();
        return false;
    }

    bool isChunked = false;
    int32_t contentLength = -1;
    while (client.connected() || client.available()) {
        String line = client.readStringUntil('\n');
        if (line == "\r" || line.length() == 0) break;
        if (startsWithIgnoreCase(line, "Transfer-Encoding:") && containsIgnoreCase(line, "chunked")) {
            isChunked = true;
        } else if (startsWithIgnoreCase(line, "Content-Length:")) {
            String val = line.substring(15);
            val.trim();
            char* endPtr = nullptr;
            const long parsed = strtol(val.c_str(), &endPtr, 10);
            if (endPtr != val.c_str() && *endPtr == '\0' && parsed >= 0) {
                contentLength = static_cast<int32_t>(parsed);
            }
        }
    }

    const bool bodyOk = isChunked
                            ? readChunkedBody(client, outBody, timeoutMs)
                            : readPlainBody(client, contentLength, outBody, timeoutMs);
    client.stop();
    if (!bodyOk) {
        outBody = "";
    }
    return bodyOk;
}

/**
 * @brief Выполняет GET-запрос с Digest-авторизацией.
 *
 * @param miner Состояние майнера.
 * @param uri Запрашиваемый URI.
 * @param outBody Тело ответа.
 * @param timeoutMs Таймаут сокета.
 * @return true если получен HTTP 200.
 */
static bool httpGetDigest(MinerInfo& miner, const char* uri, String& outBody, uint16_t timeoutMs = HTTP_TIMEOUT_MS) {
    return httpDigestRequest(miner, "GET", uri, nullptr, outBody, timeoutMs);
}

/**
 * @brief Выполняет POST-запрос с JSON-телом и Digest-авторизацией.
 *
 * @param miner Состояние майнера.
 * @param uri Запрашиваемый URI.
 * @param body JSON-тело запроса.
 * @param outBody Тело ответа.
 * @param timeoutMs Таймаут сокета.
 * @return true если получен HTTP 200.
 */
static bool httpPostJsonDigest(MinerInfo& miner, const char* uri, const String& body,
                               String& outBody, uint16_t timeoutMs = HTTP_TIMEOUT_MS) {
    return httpDigestRequest(miner, "POST", uri, &body, outBody, timeoutMs);
}

/**
 * @brief Опрашивает stats.cgi и обновляет хешрейт, аптайм и платы майнера.
 *
 * При ошибке помечает майнер офлайн и записывает сбой в backoff.
 * Количество плат ограничивается MAX_BOARDS и размером массива chain.
 *
 * @param miner Состояние майнера.
 * @return true при успешном опросе.
 */
static bool pollStats(MinerInfo& miner) {
    String body;
    if (!httpGetDigest(miner, "/cgi-bin/stats.cgi", body)) {
        markOffline(miner);
        recordFailure(miner);
        return false;
    }

    JsonDocument filter;
    filter["STATS"][0]["elapsed"] = true;
    filter["STATS"][0]["chain_num"] = true;
    filter["STATS"][0]["rate_avg"] = true;
    filter["STATS"][0]["chain"][0]["rate_real"] = true;
    filter["STATS"][0]["chain"][0]["hashrate"] = true;
    filter["STATS"][0]["chain"][0]["temp_chip"] = true;

    JsonDocument doc;
    if (deserializeJson(doc, body, DeserializationOption::Filter(filter))) {
        markOffline(miner);
        recordFailure(miner);
        return false;
    }

    JsonObject stats = doc["STATS"][0];
    miner.online = true;
    miner.failCount = 0;
    miner.backoffMs = 0;
    miner.uptime = stats["elapsed"] | 0;
    clearBoards(miner);

    JsonArray chains = stats["chain"];
    int rawChainNum = stats["chain_num"] | 0;
    if (rawChainNum < 0) rawChainNum = 0;
    size_t boardCount = static_cast<size_t>(rawChainNum);
    if (boardCount > MAX_BOARDS) boardCount = MAX_BOARDS;
    if (boardCount > chains.size()) boardCount = chains.size();
    miner.boardCount = static_cast<uint8_t>(boardCount);

    if (strcmp(miner.model, DG1) == 0) {
        miner.hashrate = 0.0f;
        for (uint8_t i = 0; i < miner.boardCount; i++) {
            miner.boards[i].hashrate = chains[i]["rate_real"] | 0.0f;
            miner.hashrate += chains[i]["hashrate"] | 0.0f;
            const char* tStr = chains[i]["temp_chip"][1] | "0";
            miner.boards[i].temperature = atof(tStr) / 1000.0f;
        }
    } else {
        miner.hashrate = (stats["rate_avg"] | 0.0f) / 1000.0f;
        for (uint8_t i = 0; i < miner.boardCount; i++) {
            miner.boards[i].hashrate = (chains[i]["rate_real"] | 0.0f) / 1000.0f;
            miner.boards[i].temperature = chains[i]["temp_chip"][3] | 0.0f;
        }
    }

    return true;
}

/**
 * @brief Опрашивает pools.cgi и обновляет пулы, воркера и poolAlert.
 *
 * При ошибке сохраняет последний успешный снимок пулов.
 *
 * @param miner Состояние майнера.
 */
static void pollPools(MinerInfo& miner) {
    String body;
    if (!httpGetDigest(miner, "/cgi-bin/pools.cgi", body)) {
        return;
    }

    JsonDocument filter;
    filter["POOLS"][0]["index"] = true;
    filter["POOLS"][0]["url"] = true;
    filter["POOLS"][0]["user"] = true;
    filter["POOLS"][0]["status"] = true;
    filter["POOLS"][0]["accepted"] = true;
    filter["POOLS"][0]["rejected"] = true;

    JsonDocument doc;
    if (deserializeJson(doc, body, DeserializationOption::Filter(filter))) {
        return;
    }

    JsonArray pools = doc["POOLS"];
    resetPools(miner);
    const size_t maxPools = sizeof(miner.pools) / sizeof(miner.pools[0]);
    miner.poolCount = static_cast<uint8_t>(min(pools.size(), maxPools));

    for (uint8_t i = 0; i < miner.poolCount; i++) {
        JsonObject p = pools[i];
        int idx = p["index"] | i;
        const char* status = p["status"] | "";
        const char* user = p["user"] | "";

        if (idx == 0 && strcmp(status, "Alive") != 0) {
            miner.poolAlert = true;
        }

        if (miner.worker[0] == '\0' && user[0] != '\0') {
            strlcpy(miner.worker, user, sizeof(miner.worker));
        }

        strlcpy(miner.pools[i].url, p["url"] | "", sizeof(miner.pools[i].url));
        strlcpy(miner.pools[i].status, status, sizeof(miner.pools[i].status));
        miner.pools[i].accepted = p["accepted"] | 0;
        miner.pools[i].rejected = p["rejected"] | 0;
    }
}

/**
 * @brief Опрашивает warning.cgi и обновляет предупреждение майнера.
 *
 * При ошибке сохраняет последнее известное предупреждение.
 *
 * @param miner Состояние майнера.
 */
static void pollWarning(MinerInfo& miner) {
    String body;
    if (!httpGetDigest(miner, "/cgi-bin/warning.cgi", body)) return;

    JsonDocument filter;
    filter["error_message"] = true;

    JsonDocument doc;
    if (deserializeJson(doc, body, DeserializationOption::Filter(filter))) return;

    const char* err = doc["error_message"] | "";
    strlcpy(miner.warning, err, sizeof(miner.warning));
}

bool pollMinerStep(MinerInfo& miner, PollStep& step) {
    switch (step) {
        case STEP_STATS: {
            if (miner.backoffMs > 0 && (millis() - miner.lastFailMs < miner.backoffMs)) {
                step = STEP_DONE;
                return true;
            }
            if (!pollStats(miner)) {
                step = STEP_DONE;
                return true;
            }
            step = STEP_POOLS;
            return false;
        }

        case STEP_POOLS: {
            pollPools(miner);
            if (strcmp(miner.model, DG1) != 0) {
                step = STEP_WARNING;
                return false;
            }
            miner.warning[0] = '\0';
            step = STEP_DONE;
            return true;
        }

        case STEP_WARNING: {
            pollWarning(miner);
            step = STEP_DONE;
            return true;
        }

        case STEP_DONE:
        default:
            return true;
    }
}

bool sendMinerCommand(MinerInfo& miner, const char* action) {
    if (miner.lastRebootMs != 0 && (millis() - miner.lastRebootMs < 180000UL)) {
        Serial.println("Command ignored: cooldown active");
        return false;
    }

    String dummy;
    if (strcmp(action, "reboot") == 0) {
        const bool ok = httpGetDigest(miner, "/cgi-bin/reboot.cgi", dummy, REBOOT_TIMEOUT_MS);
        if (ok) {
            miner.lastRebootMs = millis();
            if (miner.lastRebootMs == 0) miner.lastRebootMs = 1;
            invalidateDigest(miner.digest);
        }
        return ok;
    }
    return false;
}

bool applyPoolChanges(MinerInfo& miner, const PoolChange* changes, uint8_t count) {
    if (!changes || count == 0 || count > MAX_POOL_CHANGES) {
        Serial.println("Set pools: no valid changes");
        return false;
    }

    String body;
    if (!httpGetDigest(miner, "/cgi-bin/get_miner_conf.cgi", body, SET_CONF_TIMEOUT_MS)) {
        Serial.println("Set pools: get_miner_conf failed");
        return false;
    }

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, body);
    if (err) {
        Serial.printf("Set pools: get_miner_conf parse error (%s)\n", err.c_str());
        return false;
    }

    JsonVariant poolsVar = doc["pools"];
    if (!poolsVar.is<JsonArray>()) {
        Serial.println("Set pools: pools missing in miner config");
        return false;
    }
    JsonArray pools = poolsVar.as<JsonArray>();
    const size_t poolCount = pools.size();

    for (uint8_t c = 0; c < count; c++) {
        const uint8_t idx = changes[c].index;
        if (idx >= poolCount || !pools[idx].is<JsonObject>()) {
            Serial.printf("Set pools: invalid pool index %u (miner has %u)\n",
                          (unsigned)idx, (unsigned)poolCount);
            return false;
        }
    }

    for (uint8_t c = 0; c < count; c++) {
        pools[changes[c].index]["url"] = changes[c].url;
    }
    if (doc.overflowed()) {
        Serial.println("Set pools: JsonDocument overflow (OOM)");
        return false;
    }

    const size_t expectedLen = measureJson(doc);
    if (expectedLen == 0) {
        Serial.println("Set pools: empty serialized config");
        return false;
    }

    String requestBody;
    if (!requestBody.reserve(expectedLen)) {
        Serial.println("Set pools: requestBody OOM");
        return false;
    }
    const size_t written = serializeJson(doc, requestBody);
    if (written != expectedLen || requestBody.isEmpty()) {
        Serial.println("Set pools: serialize failed");
        return false;
    }

    String response;
    if (!httpPostJsonDigest(miner, "/cgi-bin/set_miner_conf.cgi", requestBody, response, SET_CONF_TIMEOUT_MS)) {
        Serial.println("Set pools: set_miner_conf failed");
        return false;
    }

    Serial.printf("Set pools: applied %u change(s) on %s\n",
                  (unsigned)count, miner.ip.toString().c_str());
    return true;
}