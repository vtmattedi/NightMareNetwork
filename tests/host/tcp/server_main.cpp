// The gateway's TCP server (src/Gateway/Tcp/TcpServer.cpp) on a PC, with a
// minimal gateway core: a retained vault and fan-out to the other sessions.
// Driven by server_test.py; also useful to point a TCP client at.
// SIGUSR1 closes the link the way switching the downlink off does (wills, then
// goodbye) and opens it again a moment later.
//
//   server_main <port> <key> [namespace] [heartbeatMs] [sendQueueBytes]
#include <Gateway/Tcp/TcpServer.h>
#include <chrono>
#include <csignal>
#include <esp_random.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>

using namespace NightMare;
using namespace NightMare::TcpLink;

static Server s_server;
static MessageVault s_vault;
static volatile std::sig_atomic_t s_stop = 0;
static volatile std::sig_atomic_t s_goodbye = 0;

extern "C" void esp_fill_random(void *buffer, size_t length)
{
    FILE *source = fopen("/dev/urandom", "rb");
    if (source == nullptr || fread(buffer, 1, length, source) != length)
        abort();
    fclose(source);
}

static void publish(const void *sender, Message message)
{
    if (message.persistent)
        s_vault.retainMessage(message.topic, message.payload, static_cast<uint32_t>(message.payload.size()));
    s_server.deliver(message, sender);
}

static void retained(const std::string &filter, std::vector<Message> &out)
{
    s_vault.getMessagesForTopic(filter, out);
}

static uint64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

static void randomBytes(void *out, size_t length)
{
    esp_fill_random(out, length);
}

static void *allocate(size_t size)
{
    return malloc(size);
}

static void release(void *memory)
{
    free(memory);
}

int main(int argc, char **argv)
{
    if (argc < 3)
    {
        fprintf(stderr, "usage: %s <port> <key> [namespace] [heartbeatMs] [sendQueueBytes]\n", argv[0]);
        return 2;
    }
    const char *ns = argc > 3 ? argv[3] : "home";
    ServerConfig config;
    config.port = static_cast<uint16_t>(atoi(argv[1]));
    config.key = reinterpret_cast<const uint8_t *>(argv[2]);
    config.keyLength = strlen(argv[2]);
    config.nsId = ns;
    config.nsIdLength = strlen(ns);
    // As the gateway does: the topic still fits once "nm/<ns>/" is in front.
    config.maxTopicLength = MaxTopicLength - (config.nsIdLength != 0 ? strlen("nm//") + config.nsIdLength : 0);
    config.heartbeatMs = argc > 4 ? static_cast<uint32_t>(atoi(argv[4])) : 15000;
    config.sendQueueLimit = argc > 5 ? static_cast<size_t>(atol(argv[5])) : 256 * 1024;
    const uint8_t gatewayId[6] = {0x14, 0xc1, 0x9f, 0x2d, 0x84, 0x80};
    memcpy(config.gatewayId, gatewayId, sizeof(gatewayId));

    const ServerHooks hooks = {publish, retained, nullptr, nowMs, randomBytes, allocate, release};
    if (!s_server.configure(config, hooks) || !s_server.start())
        return 1;
    std::signal(SIGTERM, [](int) { s_stop = 1; });
    std::signal(SIGINT, [](int) { s_stop = 1; });
    std::signal(SIGUSR1, [](int) { s_goodbye = 1; });
    while (!s_stop)
    {
        if (s_goodbye)
        {
            s_goodbye = 0;
            s_server.publishWills();
            s_server.goodbye(LinkReason::DOWNLINK_OFF, 10);
            if (s_server.listening())
                return 3;
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            if (!s_server.start())
                return 4;
        }
        if (!s_server.process())
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    // Everything is released, so a leak checker has something to say.
    s_server.stop();
    return 0;
}
