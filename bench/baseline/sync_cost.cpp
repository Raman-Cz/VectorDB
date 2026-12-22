// Cost of making a 4 KB append durable on this machine, by sync method. Usage: sync_cost <directory>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <vector>
int main(int argc, char** argv) {
    const std::string path = std::string(argc > 1 ? argv[1] : ".") + "/sync_cost.tmp";
    std::vector<char> block(4096, 'x');
    const char* names[] = {"write only", "fsync", "F_BARRIERFSYNC", "F_FULLFSYNC"};
    for (int method = 0; method < 4; ++method) {
        const int fd = open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (fd < 0) { std::perror("open"); return 1; }
        std::vector<double> micros;
        for (int i = 0; i < 300; ++i) {
            const auto start = std::chrono::steady_clock::now();
            if (write(fd, block.data(), block.size()) != 4096) { std::perror("write"); return 1; }
            int rc = 0;
            if (method == 1) rc = fsync(fd);
#ifdef __APPLE__
            if (method == 2) rc = fcntl(fd, F_BARRIERFSYNC);
            if (method == 3) rc = fcntl(fd, F_FULLFSYNC);
#endif
            if (rc < 0) { std::perror(names[method]); return 1; }
            micros.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
        }
        close(fd);
        std::sort(micros.begin(), micros.end());
        std::printf("%-15s p50 %8.1f us   p99 %8.1f us\n", names[method], micros[150], micros[296]);
    }
    unlink(path.c_str());
}
