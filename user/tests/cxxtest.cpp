// C++ runtime and library tests for MOS (exceptions, RTTI, static init, containers, threads).
#include <iostream>
#include <string>
#include <vector>
#include <map>
#include <unordered_map>
#include <memory>
#include <algorithm>
#include <numeric>
#include <functional>
#include <optional>
#include <stdexcept>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <typeinfo>

static int g_fail;
static void check(const char* name, bool ok) {
    std::cout << "CXXTEST " << name << (ok ? " PASS" : " FAIL") << "\n";
    if (!ok) g_fail++;
}

static int g_ctor_order = 0;
struct GlobalInit {
    int v;
    GlobalInit() : v(++g_ctor_order) {}
};
static GlobalInit g_a, g_b;
static thread_local int t_tls = 5;

struct Shape {
    virtual ~Shape() = default;
    virtual double area() const = 0;
};
struct Square : Shape {
    double s;
    explicit Square(double x) : s(x) {}
    double area() const override { return s * s; }
};
struct Circle : Shape {
    double r;
    explicit Circle(double x) : r(x) {}
    double area() const override { return 3.0 * r * r; }
};

static int g_dtor_count;
struct Tracked {
    ~Tracked() { g_dtor_count++; }
};

int main() {
    check("static_init", g_a.v == 1 && g_b.v == 2);

    // exceptions
    {
        bool caught = false;
        try {
            Tracked t1, t2;
            throw std::runtime_error("boom");
        } catch (const std::exception& e) {
            caught = std::string(e.what()) == "boom";
        }
        check("exception_runtime_error", caught && g_dtor_count == 2);
        bool oor = false;
        try {
            std::vector<int> v(3);
            v.at(10) = 1;
        } catch (const std::out_of_range&) {
            oor = true;
        }
        check("exception_out_of_range", oor);
        int x = 0;
        try { throw 42; } catch (int v) { x = v; }
        check("exception_int", x == 42);
        bool nested = false;
        try {
            try { throw std::logic_error("inner"); } catch (...) { throw; }
        } catch (const std::logic_error& e) { nested = std::string(e.what()) == "inner"; }
        check("exception_rethrow", nested);
    }

    // RTTI
    {
        std::unique_ptr<Shape> s = std::make_unique<Square>(2.0);
        check("rtti_dynamic_cast", dynamic_cast<Square*>(s.get()) && !dynamic_cast<Circle*>(s.get()));
        check("rtti_typeid", typeid(*s) == typeid(Square) && std::string(typeid(*s).name()).find("Square") != std::string::npos);
    }

    // containers and algorithms
    {
        std::vector<std::unique_ptr<Shape>> shapes;
        for (int i = 1; i <= 4; i++) {
            if (i % 2) shapes.push_back(std::make_unique<Square>(i));
            else shapes.push_back(std::make_unique<Circle>(i));
        }
        double total = 0;
        for (auto& s : shapes) total += s->area();
        check("vector_unique_ptr", total == 1 + 12 + 9 + 48);

        std::vector<int> v = {5, 3, 9, 1, 7, 2, 8, 6, 4, 0};
        for (int i = 0; i < 200; i++) v.push_back((i * 37) % 101);
        std::sort(v.begin(), v.end());
        bool sorted = true;
        for (size_t i = 1; i < v.size(); i++) if (v[i - 1] > v[i]) sorted = false;
        check("sort_order", sorted);
        check("accumulate", std::accumulate(v.begin(), v.begin() + 10, 0) >= 0);
        auto it = std::find(v.begin(), v.end(), 100);
        check("find", it != v.end() && *it == 100);

        std::string s = "Hello";
        s += ", ";
        s += std::string("MOS") + "!";
        check("string_concat", s == "Hello, MOS!" && s.size() == 11);
        check("string_find", s.find("MOS") == 7 && s.substr(7, 3) == "MOS" && s.find('z') == std::string::npos);
        check("to_string", std::to_string(-123) == "-123" && std::stoi("456") == 456);

        std::map<std::string, int> m;
        m["banana"] = 2;
        m["apple"] = 1;
        m["cherry"] = 3;
        std::string order;
        for (auto& [k, val] : m) order += k[0];
        check("map_ordered", order == "abc" && m.at("cherry") == 3 && m.count("x") == 0);

        std::unordered_map<int, std::string> um;
        for (int i = 0; i < 1000; i++) um[i] = std::to_string(i * 2);
        check("unordered_map", um.size() == 1000 && um[500] == "1000" && um.erase(3) == 1 && !um.contains(3));

        std::shared_ptr<int> sp = std::make_shared<int>(9);
        std::weak_ptr<int> wp = sp;
        {
            auto sp2 = sp;
            check("shared_ptr_count", sp.use_count() == 2);
        }
        check("weak_ptr", wp.lock() && *wp.lock() == 9);
        sp.reset();
        check("weak_ptr_expired", wp.expired());

        std::function<int(int)> f = [k = 10](int a) { return a + k; };
        check("function", f(5) == 15);
        std::optional<int> o;
        check("optional", !o && o.value_or(3) == 3 && (o = 4, *o == 4));
    }

    // threads
    {
        std::mutex mu;
        std::atomic<int> acount{0};
        long counter = 0;
        std::vector<std::thread> ts;
        for (int i = 0; i < 4; i++)
            ts.emplace_back([&] {
                for (int j = 0; j < 5000; j++) {
                    std::lock_guard<std::mutex> g(mu);
                    counter++;
                    acount++;
                }
                t_tls = 99;
            });
        for (auto& t : ts) t.join();
        check("thread_mutex", counter == 20000 && acount.load() == 20000);
        check("thread_local", t_tls == 5);

        std::condition_variable cv;
        bool ready = false;
        int got = 0;
        std::thread consumer([&] {
            std::unique_lock<std::mutex> l(mu);
            cv.wait(l, [&] { return ready; });
            got = 1;
        });
        {
            std::lock_guard<std::mutex> g(mu);
            ready = true;
        }
        cv.notify_all();
        consumer.join();
        check("condition_variable", got == 1);
    }

    std::cout << "CXXTEST-DONE fail=" << g_fail << std::endl;
    return g_fail ? 1 : 0;
}
