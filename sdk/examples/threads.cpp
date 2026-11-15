// Threads: std::thread workers summing a range, synchronised with std::mutex.
#include <iostream>
#include <thread>
#include <mutex>
#include <vector>

int main() {
    unsigned n = std::thread::hardware_concurrency();
    std::mutex mu;
    long long total = 0;
    std::vector<std::thread> workers;
    for (unsigned t = 0; t < n; t++) {
        workers.emplace_back([&, t] {
            long long local = 0;
            for (long long i = t; i < 1000000; i += n) local += i;
            std::lock_guard<std::mutex> g(mu);
            total += local;
        });
    }
    for (auto& w : workers) w.join();
    std::cout << n << " threads computed sum = " << total << (total == 499999500000LL ? " (correct)" : " (WRONG)")
              << std::endl;
    return 0;
}
