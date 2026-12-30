#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <initializer_list>
#include <numeric>
#include <stdexcept>
#include <string>
#include <system_error>
#include <sys/time.h>
#include <vector>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <string_view>
#include <unistd.h>
#include <iostream>
#include <netinet/in.h>
#include <sys/socket.h>
#include <arpa/inet.h>
using namespace std;

bool sendAll(int fileDescriptor, string_view request)
{
    while (!request.empty())
    {
        ssize_t sent = send(fileDescriptor, request.data(), request.size(), MSG_NOSIGNAL);
        if (sent == -1)
        {
            if (errno == EINTR)
                continue;
            perror("send");
            return false;
        }
        if (sent == 0)
        {
            cerr << "Socket made no progress while sending a request\n";
            return false;
        }
        request.remove_prefix(static_cast<size_t>(sent));
    }
    return true;
}

// Return exactly one RESP2 frame, retaining any bytes from subsequent replies.
class ReplyReader
{
    int fd;
    string buffer;
    size_t cursor = 0;
    static constexpr size_t maxFrame = 16 * 1024 * 1024;

    void receive()
    {
        char chunk[8192];
        ssize_t count;
        do
        {
            count = recv(fd, chunk, sizeof(chunk), 0);
        } while (count < 0 && errno == EINTR);

        if (count < 0)
            throw system_error(errno, generic_category(), "recv");
        if (count == 0)
            throw runtime_error("Server closed the connection before a complete reply");
        buffer.append(chunk, count);
    }

    static int64_t number(string_view text)
    {
        int64_t value;
        const char* end = text.data() + text.size();
        auto result = from_chars(text.data(), end, value);
        if (result.ec != errc{} || result.ptr != end)
            throw runtime_error("Invalid RESP integer or length");
        return value;
    }

    void readFrame(unsigned depth)
    {
        if (depth > 64)
            throw runtime_error("RESP nesting limit exceeded");

        size_t end = buffer.find("\r\n", cursor);
        while (end == string::npos)
        {
            if (buffer.size() >= maxFrame)
                throw runtime_error("RESP reply too large");
            size_t resume = buffer.empty() ? 0 : buffer.size() - 1;
            receive();
            end = buffer.find("\r\n", max(cursor, resume));
        }
        if (end == cursor || end + 2 > maxFrame)
            throw runtime_error("Invalid RESP header");

        char type = buffer[cursor];
        string_view header(buffer.data() + cursor + 1, end - cursor - 1);
        cursor = end + 2;
        if (type == '+' || type == '-')
            return;
        if (type == ':')
        {
            number(header);
            return;
        }
        if (type != '$' && type != '*')
            throw runtime_error("Unknown RESP reply type");

        int64_t length = number(header);
        if (length == -1)
            return;
        if (length < 0 || static_cast<size_t>(length) > maxFrame - cursor)
            throw runtime_error("Invalid RESP length");
        if (type == '*')
        {
            for (int64_t i = 0; i < length; ++i)
                readFrame(depth + 1);
            return;
        }

        cursor += length;
        if (cursor + 2 > maxFrame)
            throw runtime_error("Bulk reply too large");
        while (buffer.size() < cursor + 2)
            receive();
        if (buffer.compare(cursor, 2, "\r\n") != 0)
            throw runtime_error("Invalid bulk string terminator");
        cursor += 2;
    }

public:
    explicit ReplyReader(int socketFd) : fd(socketFd) {}

    // The view remains valid until the next call to readReply().
    string_view readReply()
    {
        buffer.erase(0, cursor);
        cursor = 0;
        readFrame(0);
        return string_view(buffer.data(), cursor);
    }
};

string bulk(string_view value)
{
    string frame = "$";
    frame += to_string(value.size());
    frame += "\r\n";
    frame += value;
    frame += "\r\n";
    return frame;
}

string command(initializer_list<string_view> arguments)
{
    string request = "*";
    request += to_string(arguments.size());
    request += "\r\n";
    for (auto argument : arguments)
        request += bulk(argument);
    return request;
}

using Clock = chrono::steady_clock;
constexpr size_t payloadSize = 128;
constexpr size_t warmupCount = 1000;
constexpr size_t requestCount = 10000;

void printReport(vector<int64_t>& samples, double seconds)
{
    sort(samples.begin(), samples.end());
    double mean = accumulate(samples.begin(), samples.end(), 0.0) / samples.size();
    // Nearest rank, converted from a one-based rank to a zero-based index.
    auto percentile = [&](size_t percent) {
        return samples[(percent * samples.size() + 99) / 100 - 1] / 1000.0;
    };

    cout << fixed << setprecision(3)
         << "GET benchmark (1 connection, pipeline depth 1)\n"
         << "Payload: " << payloadSize << " bytes\n"
         << "Warm-up: " << warmupCount << " GETs\n"
         << "Verified: " << samples.size() << " timed GETs\n"
         << "Duration: " << seconds << " s\n"
         << "Throughput: " << samples.size() / seconds << " req/s\n"
         << "Latency (us)\n"
         << "  min   " << samples.front() / 1000.0 << '\n'
         << "  mean  " << mean / 1000.0 << '\n'
         << "  p50   " << percentile(50) << '\n'
         << "  p95   " << percentile(95) << '\n'
         << "  p99   " << percentile(99) << '\n'
         << "  max   " << samples.back() / 1000.0 << '\n';
}

void runBenchmark(int fd)
{
    ReplyReader reader(fd);
    auto exchangeRequest = [&](string_view request) {
        if (!sendAll(fd, request))
            throw runtime_error("Could not send request");
        return reader.readReply();
    };

    if (exchangeRequest(command({"PING"})) != "+PONG\r\n")
        throw runtime_error("Expected PONG");

    const string key = "benchmark:" + to_string(getpid()) + ":" +
                       to_string(Clock::now().time_since_epoch().count());
    const string value(payloadSize, 'x');
    const string getRequest = command({"GET", key});
    const string expected = bulk(value);
    const string cleanup = command({"DEL", key});
    vector<int64_t> samples;
    samples.reserve(requestCount);

    if (exchangeRequest(command({"SET", key, value})) != "+OK\r\n")
        throw runtime_error("SET failed");

    auto verify = [&](string_view reply, size_t index, string_view stage) {
        if (reply != expected)
        {
            sendAll(fd, cleanup);
            throw runtime_error(string(stage) + " GET " + to_string(index + 1) +
                                " returned an incorrect value");
        }
    };

    for (size_t i = 0; i < warmupCount; ++i)
        verify(exchangeRequest(getRequest), i, "Warm-up");

    const auto start = Clock::now();
    for (size_t i = 0; i < requestCount; ++i)
    {
        const auto sent = Clock::now();
        const auto reply = exchangeRequest(getRequest);
        const auto received = Clock::now();
        verify(reply, i, "Timed");
        samples.push_back(chrono::duration_cast<chrono::nanoseconds>(received - sent).count());
    }
    const double seconds = chrono::duration<double>(Clock::now() - start).count();

    if (exchangeRequest(cleanup) != ":1\r\n")
        throw runtime_error("DEL failed to remove the benchmark key");
    printReport(samples, seconds);
}

// first connect to the port at which redis is running
int main(int argc, char* argv[])
{

    int port = 6969;
    if (argc > 1)
    {
        string_view argument = argv[1];
        const char* end = argument.data() + argument.size();
        auto result = from_chars(argument.data(), end, port);
        if (argc != 2 || result.ec != errc{} || result.ptr != end || port < 1 || port > 65535)
        {
            cerr << "Usage: " << argv[0] << " [port 1-65535]\n";
            return 1;
        }
    }

    // create a client socket from which data is sent
    int fileDescriptor = socket(AF_INET, SOCK_STREAM, 0);
    if (fileDescriptor == -1)
    {
        perror("socket");
        return 1;
    }

    sockaddr_in connectionDetails{};
    connectionDetails.sin_port = htons(port);
    connectionDetails.sin_family = AF_INET;

    // this function converts ip string into network byte order
    int conversionStatus = inet_pton(AF_INET, "127.0.0.1", &connectionDetails.sin_addr);
    if (conversionStatus != 1)
    {
        cerr << "Invalid server address\n";
        close(fileDescriptor);
        return 1;
    }

    int connectionStatus = connect(fileDescriptor,reinterpret_cast<const sockaddr *>(&connectionDetails),sizeof(connectionDetails));
    if (connectionStatus == -1)
    {
        perror("connect");
        close(fileDescriptor);
        return 1;
    }

    timeval timeout{5, 0};
    if (setsockopt(fileDescriptor, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == -1 ||
        setsockopt(fileDescriptor, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == -1)
    {
        perror("socket timeout");
        close(fileDescriptor);
        return 1;
    }

    int status = 0;
    try
    {
        runBenchmark(fileDescriptor);
    }
    catch (const exception& error)
    {
        cerr << "Benchmark failed: " << error.what() << '\n';
        status = 1;
    }
    if (close(fileDescriptor) == -1)
    {
        perror("close");
        return 1;
    }
    return status;
}
