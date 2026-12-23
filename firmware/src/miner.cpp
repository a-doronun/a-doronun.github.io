#include "miner.h"
#include "config.h"
#include <ESP8266WiFi.h>
#include <ArduinoJson.h>
#include <Hash.h>

static constexpr uint16_t HTTP_TIMEOUT_MS = 1000;
static constexpr uint16_t REBOOT_TIMEOUT_MS = 5000;
static constexpr uint16_t SET_CONF_TIMEOUT_MS = 5000;
static constexpr unsigned long MAX_BACKOFF_MS = 120000UL;

static void clearBoards(MinerInfo& miner) {
    miner.boardCount = 0;
    for (auto& board : miner.boards) {
        board = BoardInfo{};
    }
}

static void resetPools(MinerInfo& miner) {
    miner.poolCount = 0;
    miner.poolAlert = false;
    miner.worker[0] = '\0';
    for (auto& pool : miner.pools) {
        pool = PoolInfo{};
    }
}

static void invalidateDigest(DigestCache& cache) {
    cache.valid = false;
    cache.realm[0] = '\0';
    cache.nonce[0] = '\0';
    cache.qop[0] = '\0';
    cache.nc = 1;
}

// При сбое stats.cgi помечаем майнер офлайн, но сохраняем последний успешный
// снимок телеметрии (hashrate, платы, пулы, worker, warning) для диагностики.
static void markOffline(MinerInfo& miner) {
    miner.online = false;
    invalidateDigest(miner.digest);
}

static void recordFailure(MinerInfo& miner) {
    if (miner.failCount < 3) {
        miner.failCount++;
    }
    unsigned long nextDelay = static_cast<unsigned long>(POLL_INTERVAL_MS) << miner.failCount;
    miner.backoffMs = (nextDelay > MAX_BACKOFF_MS) ? MAX_BACKOFF_MS : nextDelay;
    miner.lastFailMs = millis();
}

static String md5Hex(const String& text) {
    MD5Builder md5;
    md5.begin();
    md5.add(text);
    md5.calculate();
    return md5.toString();
}

static String getDigestParam(const String& header, const String& key) {
    String pattern = key + "=\"";
    int start = header.indexOf(pattern);
    if (start == -1) return "";
    start += pattern.length();
    int end = header.indexOf('"', start);
    return (end == -1) ? "" : header.substring(start, end);
}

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

static String buildDigestHeader(const char* method, const char* uri, DigestCache& cache) {
    String ha1 = md5Hex(String(MINER_USER) + ":" + String(cache.realm) + ":" + String(MINER_PASS));
    String ha2 = md5Hex(String(method) + ":" + String(uri));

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

    // Фоллбек на RFC 2069, если сервер не прислал qop
    String resp = md5Hex(ha1 + ":" + String(cache.nonce) + ":" + ha2);
    return "Digest username=\"" MINER_USER "\", realm=\"" + String(cache.realm) +
           "\", nonce=\"" + String(cache.nonce) + "\", uri=\"" + String(uri) +
           "\", response=\"" + resp + "\"";
}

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
        client.write(reinterpret_cast<const uint8_t*>(jsonBody->c_str()), jsonBody->length());
    }
    return true;
}

static bool httpDigestRequest(MinerInfo& miner, const char* method, const char* uri,
                              const String* requestBody, String& outBody, uint16_t timeoutMs) {
    WiFiClient client;
    String auth;

    // 1. Если есть кэшированный nonce — шлём Authorization сразу с первого запроса
    if (miner.digest.valid) {
        auth = buildDigestHeader(method, uri, miner.digest);
        if (!sendHttpRequest(client, miner.ip, method, uri, &auth, requestBody, timeoutMs)) {
            return false;
        }
    } else {
        if (!sendHttpRequest(client, miner.ip, method, uri, nullptr, requestBody, timeoutMs)) {
            return false;
        }
    }

    String statusLine = client.readStringUntil('\n');

    // 2. Если получили 401 (первый запрос или устаревший nonce) — обновляем кэш и повторяем
    if (statusLine.startsWith("HTTP/1.1 401") || statusLine.startsWith("HTTP/1.0 401")) {
        String wwwAuth = "";
        while (client.connected() || client.available()) {
            String line = client.readStringUntil('\n');
            if (line == "\r" || line.length() == 0) break;
            if (line.startsWith("WWW-Authenticate:")) {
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

        // Если сервер прислал несколько вариантов qop (например "auth,auth-int"), берём "auth"
        qop = pickAuthQop(qop);

        strlcpy(miner.digest.realm, realm.c_str(), sizeof(miner.digest.realm));
        strlcpy(miner.digest.nonce, nonce.c_str(), sizeof(miner.digest.nonce));
        strlcpy(miner.digest.qop, qop.c_str(), sizeof(miner.digest.qop));
        miner.digest.nc = 1;
        miner.digest.valid = true;

        auth = buildDigestHeader(method, uri, miner.digest);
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
    while (client.connected() || client.available()) {
        String line = client.readStringUntil('\n');
        if (line == "\r" || line.length() == 0) break;
        if (line.indexOf("Transfer-Encoding: chunked") != -1) isChunked = true;
    }

    outBody = "";
    if (!isChunked) {
        outBody = client.readString();
    } else {
        while (client.connected() || client.available()) {
            String sizeLine = client.readStringUntil('\n');
            sizeLine.trim();
            if (sizeLine.isEmpty()) continue;
            uint32_t chunkLen = strtoul(sizeLine.c_str(), nullptr, 16);
            if (chunkLen == 0) break;

            char buf[129];
            uint32_t remaining = chunkLen;
            while (remaining > 0) {
                size_t toRead = min((uint32_t)sizeof(buf) - 1, remaining);
                size_t readNow = client.readBytes(buf, toRead);
                if (readNow == 0) break;
                buf[readNow] = '\0';
                outBody += buf;
                remaining -= readNow;
            }
            client.readStringUntil('\n');
        }
    }
    client.stop();
    return true;
}

static bool httpGetDigest(MinerInfo& miner, const char* uri, String& outBody, uint16_t timeoutMs = HTTP_TIMEOUT_MS) {
    return httpDigestRequest(miner, "GET", uri, nullptr, outBody, timeoutMs);
}

static bool httpPostJsonDigest(MinerInfo& miner, const char* uri, const String& body,
                               String& outBody, uint16_t timeoutMs = HTTP_TIMEOUT_MS) {
    return httpDigestRequest(miner, "POST", uri, &body, outBody, timeoutMs);
}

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
    miner.boardCount = min((int)(stats["chain_num"] | 0), 4);
    JsonArray chains = stats["chain"];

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

static void pollPools(MinerInfo& miner) {
    String body;
    // При ошибке оставляем последний успешный снимок пулов, а не затираем его.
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
    miner.poolCount = min((int)pools.size(), 3);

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

static void pollWarning(MinerInfo& miner) {
    String body;
    // При ошибке оставляем последнее известное предупреждение.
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
    if (millis() - miner.lastRebootMs < 180000UL && miner.lastRebootMs != 0) {
        Serial.println("Command ignored: cooldown active");
        return false;
    }

    String dummy;
    if (strcmp(action, "reboot") == 0) {
        miner.lastRebootMs = millis();
        bool ok = httpGetDigest(miner, "/cgi-bin/reboot.cgi", dummy, REBOOT_TIMEOUT_MS);
        if (ok) {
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

    // Сначала проверяем все индексы, чтобы не применить частичный набор.
    for (uint8_t c = 0; c < count; c++) {
        const uint8_t idx = changes[c].index;
        if (idx >= poolCount || !pools[idx].is<JsonObject>()) {
            Serial.printf("Set pools: invalid pool index %u (miner has %u)\n",
                          (unsigned)idx, (unsigned)poolCount);
            return false;
        }
    }

    // Меняем только url, сохраняя user/pass и все остальные поля конфига.
    for (uint8_t c = 0; c < count; c++) {
        pools[changes[c].index]["url"] = changes[c].url;
    }

    String requestBody;
    requestBody.reserve(measureJson(doc));
    serializeJson(doc, requestBody);

    String response;
    if (!httpPostJsonDigest(miner, "/cgi-bin/set_miner_conf.cgi", requestBody, response, SET_CONF_TIMEOUT_MS)) {
        Serial.println("Set pools: set_miner_conf failed");
        return false;
    }

    Serial.printf("Set pools: applied %u change(s) on %s\n",
                  (unsigned)count, miner.ip.toString().c_str());
    return true;
}