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

constexpr uint8_t MAX_BOARDS = 4;
constexpr uint8_t MAX_POOL_CHANGES = 3;
constexpr size_t POOL_URL_MAX = 128;

struct PoolInfo {
    char url[POOL_URL_MAX] = "";
    char status[16] = "";
    uint32_t accepted = 0;
    uint32_t rejected = 0;
};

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
    BoardInfo boards[MAX_BOARDS];

    char worker[48] = "";
    uint8_t poolCount = 0;
    PoolInfo pools[MAX_POOL_CHANGES];
    bool poolAlert = false;
    char warning[128] = "";

    DigestCache digest;
    uint8_t failCount = 0;
    unsigned long lastFailMs = 0;
    unsigned long backoffMs = 0;
    unsigned long lastRebootMs = 0;
};

/**
 * @brief Выполняет один шаг опроса майнера.
 *
 * @param miner Состояние майнера.
 * @param step Текущий шаг опроса; обновляется на следующий.
 * @return true когда опрос этого майнера завершён.
 */
bool pollMinerStep(MinerInfo& miner, PollStep& step);

/**
 * @brief Выполняет управляющую команду майнера.
 *
 * Поддерживает reboot с cooldown 180 с после успешной перезагрузки.
 *
 * @param miner Состояние майнера.
 * @param action Имя команды.
 * @return true при успешном HTTP-запросе.
 */
bool sendMinerCommand(MinerInfo& miner, const char* action);

/**
 * @brief Меняет URL указанных пулов через Read-Modify-Write.
 *
 * Читает конфиг из get_miner_conf.cgi, меняет только pools[index].url,
 * сохраняя user, pass и остальные поля, и отправляет конфиг обратно
 * через set_miner_conf.cgi.
 *
 * @param miner Состояние майнера.
 * @param changes Список изменений.
 * @param count Количество изменений.
 * @return true если изменения успешно применены.
 */
bool applyPoolChanges(MinerInfo& miner, const PoolChange* changes, uint8_t count);