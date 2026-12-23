#pragma once
#include <Arduino.h>
#include <IPAddress.h>

enum PollStep : uint8_t {
    STEP_STATS = 0,
    STEP_POOLS,
    STEP_WARNING,
    STEP_DONE
};

struct DigestCache {
    bool valid = false;
    char realm[64] = "";
    char nonce[96] = "";
    char qop[16] = "";
    uint32_t nc = 1;
};

struct BoardInfo {
    float hashrate = 0.0f;
    float temperature = 0.0f;
};

struct PoolInfo {
    char url[80] = "";
    char status[16] = "";
    uint32_t accepted = 0;
    uint32_t rejected = 0;
};

constexpr uint8_t MAX_POOL_CHANGES = 3;
constexpr size_t POOL_URL_MAX = 128;

struct PoolChange {
    uint8_t index = 0;
    char url[POOL_URL_MAX] = "";
};

struct MinerInfo {
    const char* model;
    IPAddress ip;
    bool online = false;
    float hashrate = 0.0f;
    uint32_t uptime = 0;
    uint8_t boardCount = 0;
    BoardInfo boards[4];

    char worker[48] = "";
    uint8_t poolCount = 0;
    PoolInfo pools[3];
    bool poolAlert = false;
    char warning[128] = "";

    DigestCache digest;
    uint8_t failCount = 0;
    unsigned long lastFailMs = 0;
    unsigned long backoffMs = 0;
    unsigned long lastRebootMs = 0;
};

// Выполняет один шаг опроса майнера. Возвращает true, когда опрос этого майнера завершён.
bool pollMinerStep(MinerInfo& miner, PollStep& step);
bool sendMinerCommand(MinerInfo& miner, const char* action);
// Read-Modify-Write: читает get_miner_conf.cgi, меняет только url указанных пулов
// и отправляет конфиг обратно через set_miner_conf.cgi.
bool applyPoolChanges(MinerInfo& miner, const PoolChange* changes, uint8_t count);