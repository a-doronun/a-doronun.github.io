#pragma once
#include <Arduino.h>
#include <IPAddress.h>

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

struct MinerInfo {
    const char* model;
    IPAddress ip;
    bool online = false;
    float hashrate = 0.0f;
    uint32_t uptime = 0;
    uint8_t boardCount = 0;
    BoardInfo boards[4];

    // Данные по пулам и воркеру
    char worker[48] = "";
    uint8_t poolCount = 0;
    PoolInfo pools[3];
    bool poolAlert = false;
    char warning[128] = "";

    unsigned long lastRebootMs = 0;
};

bool pollMiner(MinerInfo& miner);
bool sendMinerCommand(MinerInfo& miner, const char* action);