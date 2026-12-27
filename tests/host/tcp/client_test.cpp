// The board's TCP client (src/Network/Tcp/TcpClient.cpp) against the gateway's
// real server, over real sockets.
//
//   client_test <port> <key> <server pid>
#include <Network/Tcp/TcpClient.h>
#include <chrono>
#include <csignal>
#include <esp_random.h>
#include <memory>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>

using namespace NightMare;
using namespace NightMare::TcpLink;

static int checks = 0, failures = 0;
#define CHECK(c)                                                 \
    do                                                           \
    {                                                            \
        ++checks;                                                \
        if (!(c))                                                \
        {                                                        \
            ++failures;                                          \
            printf("FAIL line %d: %s\n", __LINE__, #c);          \
        }                                                        \
    } while (0)

extern "C" void esp_fill_random(void *buffer, size_t length)
{
    FILE *source = fopen("/dev/urandom", "rb");
    if (source == nullptr || fread(buffer, 1, length, source) != length)
        abort();
    fclose(source);
}

struct Node
{
    Client client;
    std::vector<std::string> got; // "topic=payload", "!" first when retained
    Node()
    {
        client.onMessage([this](const std::string &t, const std::string &p, bool retained) {
            got.push_back((retained ? "!" : "") + t + "=" + p);
        });
    }
    void run(int ms)
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end && client.poll(10)) {}
    }
    bool has(const std::string &what) const
    {
        for (const std::string &one : got)
            if (one == what)
                return true;
        return false;
    }
    bool say(const char *topic, const std::string &payload, bool retained = false)
    {
        return client.publish(topic, reinterpret_cast<const uint8_t *>(payload.data()), payload.size(), retained);
    }
};

int main(int argc, char **argv)
{
    if (argc != 4)
        return 2;
    Client::Settings settings;
    settings.host = "127.0.0.1";
    settings.port = static_cast<uint16_t>(atoi(argv[1]));
    settings.key = argv[2];
    settings.nsId = "home";
    settings.clientId[5] = 1;
    Client::Settings other = settings;
    other.clientId[5] = 2;

    Node a, b;
    // Refused for the right reason.
    Client::Settings wrong = settings;
    wrong.key[0] ^= 1;
    CHECK(!a.client.open(wrong) && a.client.error() == "wrong network key");
    wrong = settings;
    wrong.nsId = "farm";
    CHECK(!a.client.open(wrong) && a.client.error() == "the gateway did not answer the login: another namespace?");
    wrong = settings;
    wrong.nsId = "";
    CHECK(!a.client.open(wrong));
    wrong = settings;
    wrong.key = "short";
    CHECK(!a.client.open(wrong));
    wrong = settings;
    wrong.port = 1;
    CHECK(!a.client.open(wrong) && a.client.error() == "no gateway answers at 127.0.0.1");
    CHECK(!a.client.connected() && !a.say("adler/status", "x"));

    CHECK(a.client.open(settings) && b.client.open(other));
    CHECK(a.client.gatewayId() == "ESP-NM-14C19F2D8480");
    CHECK(b.client.subscribe("adler/#"));
    CHECK(a.client.subscribe("adler/resource/+/set"));
    b.run(100);
    a.run(50);

    CHECK(a.say("adler/status", "on", true));
    CHECK(b.say("adler/resource/fan/set", "true"));
    a.run(100);
    b.run(100);
    CHECK(b.has("adler/status=on"));
    CHECK(a.has("adler/resource/fan/set=true"));
    CHECK(!a.has("adler/status=on")); // never back to who sent it

    // The largest message, a burst, and what does not fit.
    const std::string big(MaxData - 2 - strlen("adler/manifest/msgpack"), 'm');
    CHECK(a.say("adler/manifest/msgpack", big, true));
    CHECK(!a.say("adler/manifest/msgpack", big + "m", true));
    CHECK(!a.say("adler/+/x", "1") && !a.say("", "1") && !a.client.subscribe(""));
    for (int i = 0; i < 200; ++i)
        CHECK(a.say("adler/resource/n/state", std::to_string(i)));
    b.run(400);
    CHECK(b.has("adler/manifest/msgpack=" + big));
    CHECK(b.has("adler/resource/n/state=0") && b.has("adler/resource/n/state=199"));

    // Two tasks may send at once.
    b.got.clear();
    std::thread second([&] {
        for (int i = 0; i < 200; ++i)
            a.say("adler/resource/x/state", "x");
    });
    for (int i = 0; i < 200; ++i)
        a.say("adler/resource/y/state", "y");
    second.join();
    b.run(400);
    CHECK(b.got.size() == 400 && a.client.poll(0));

    // Retained replay, marked as such.
    b.got.clear();
    CHECK(b.client.unsubscribe("adler/#") && b.client.subscribe("adler/status"));
    b.run(100);
    CHECK(b.got.size() == 1 && b.has("!adler/status=on"));

    // Heartbeats keep a quiet session alive: the server's is 1 s here.
    std::thread quiet([&] { a.run(4500); });
    b.run(4500);
    quiet.join();
    CHECK(a.client.connected() && b.client.connected());

    // A full table: the node hears which filter was refused, and keeps its session.
    std::vector<std::string> refused;
    a.client.onRefused([&](const std::string &filter) { refused.push_back(filter); });
    for (int i = 0; i < 130; ++i)
        a.client.subscribe(("full/" + std::to_string(i)).c_str());
    a.run(400);
    CHECK(a.client.connected());
    // One was already held, so the last three do not fit in 128.
    CHECK(refused.size() == 3 && refused.back() == "full/129");
    CHECK(a.client.unsubscribe("full/0") && a.client.subscribe("full/129"));
    a.run(200);
    CHECK(refused.size() == 3);
    a.client.onRefused(nullptr);

    // Last Will: a goodbye discards it, a drop publishes it.
    const uint8_t off[] = {'o', 'f', 'f'};
    CHECK(a.client.setLastWill("adler/status", off, 3, true));
    a.run(50);
    b.got.clear();
    a.client.close(true);
    b.run(200);
    CHECK(b.got.empty());
    CHECK(a.client.open(settings) && a.client.setLastWill("adler/status", off, 3, true));
    a.run(50);
    a.client.close(false);
    b.run(200);
    CHECK(b.has("adler/status=off"));
    CHECK(a.client.open(settings) && a.client.setLastWill("adler/status", off, 3, true) && a.client.clearLastWill());
    a.run(50);
    b.got.clear();
    a.client.close(false);
    b.run(200);
    CHECK(b.got.empty());

    // The gateway switches the link off: told why, and for how long.
    CHECK(a.client.open(settings));
    kill(atoi(argv[3]), SIGUSR1);
    a.run(1000);
    CHECK(!a.client.connected() && a.client.retryAfterS() == 10);
    CHECK(a.client.error() == "the gateway said goodbye: downlink turned off" ||
          (printf("  said: %s\n", a.client.error().c_str()), false));
    bool back = false;
    for (int i = 0; i < 30 && !back; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        back = a.client.open(settings);
    }
    CHECK(back);

    // Full: eight sessions, and the ninth is told so.
    std::vector<std::unique_ptr<Node>> crowd;
    for (uint8_t i = 0; i < 9; ++i)
    {
        crowd.push_back(std::make_unique<Node>());
        Client::Settings one = settings;
        one.clientId[4] = 7;
        one.clientId[5] = i;
        crowd.back()->client.open(one);
    }
    int in = a.client.poll(0) ? 1 : 0;
    for (auto &one : crowd)
        in += one->client.connected() ? 1 : 0;
    CHECK(in == 8);
    CHECK(!crowd.back()->client.connected());
    CHECK(crowd.back()->client.error() == "the gateway said goodbye: session table full" ||
          (printf("  said: %s\n", crowd.back()->client.error().c_str()), false));

    // The gateway dies without a word.
    crowd.clear();
    kill(atoi(argv[3]), SIGSTOP);
    a.run(6000);
    CHECK(!a.client.connected() && a.client.error() == "the gateway went silent");
    kill(atoi(argv[3]), SIGCONT);

    printf("tcp client: %d checks, %d failure(s)\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
