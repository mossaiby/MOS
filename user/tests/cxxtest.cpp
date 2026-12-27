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

#include <iomanip>
#include <sstream>
#include <fstream>
#include <deque>
#include <list>
#include <queue>
#include <stack>
#include <tuple>
#include <cstdio>
#include <cstring>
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

// Phase 59: deque, list, queue, stack, tuple, algorithms, exact printf floats, iostream
// formatting, string and file streams.
template <class C> static std::string join(const C& c) {
    std::ostringstream o;
    bool first = true;
    for (const auto& v : c) { if (!first) o << ','; o << v; first = false; }
    return o.str();
}

struct Key { int k, order; };
static int g_live;
struct Counted {
    int v;
    Counted(int x) : v(x) { g_live++; }
    Counted(const Counted& o) : v(o.v) { g_live++; }
    ~Counted() { g_live--; }
};

static void tests59() {
    // deque
    {
        std::deque<int> d;
        for (int i = 0; i < 1000; i++) { d.push_back(i); d.push_front(-i - 1); }
        bool ok = d.size() == 2000 && d.front() == -1000 && d.back() == 999 && d[1000] == 0;
        for (int i = 0; i < 500; i++) { d.pop_front(); d.pop_back(); }
        ok = ok && d.size() == 1000 && d.front() == -500 && d.back() == 499;
        d.insert(d.begin() + 500, 7777);
        ok = ok && d[500] == 7777 && d[501] == 0 && d.size() == 1001;
        d.erase(d.begin(), d.begin() + 500);
        ok = ok && d.front() == 7777 && d.size() == 501;
        std::sort(d.begin(), d.end(), std::greater<>());
        ok = ok && d.front() == 7777 && d.back() == 0;
        bool threw = false;
        try { d.at(5000); } catch (const std::out_of_range&) { threw = true; }
        g_live = 0;
        { std::deque<Counted> dc; for (int i = 0; i < 300; i++) dc.emplace_back(i); dc.erase(dc.begin() + 10, dc.begin() + 20); }
        check("deque", ok && threw && g_live == 0);
    }
    // list
    {
        std::list<int> l = {5, 3, 9, 1, 3, 7};
        l.sort();
        bool ok = join(l) == "1,3,3,5,7,9";
        l.unique();
        ok = ok && join(l) == "1,3,5,7,9";
        std::list<int> m = {2, 4, 6};
        l.merge(m);
        ok = ok && join(l) == "1,2,3,4,5,6,7,9" && m.empty();
        l.reverse();
        ok = ok && join(l) == "9,7,6,5,4,3,2,1";
        auto it = std::find(l.begin(), l.end(), 5);
        std::list<int> o = {100, 200};
        l.splice(it, o);
        ok = ok && join(l) == "9,7,6,100,200,5,4,3,2,1" && o.empty() && *it == 5;
        l.remove_if([](int x) { return x % 2 == 0; });
        ok = ok && join(l) == "9,7,5,3,1" && l.size() == 5;
        std::list<Key> ks;
        for (int i = 0; i < 50; i++) ks.push_back({i % 5, i});
        ks.sort([](const Key& a, const Key& b) { return a.k < b.k; });
        bool stable = true;
        for (auto a = ks.begin(), b = std::next(a); b != ks.end(); ++a, ++b)
            if (a->k == b->k && a->order > b->order) stable = false;
        check("list", ok && stable && ks.size() == 50);
    }
    // queue, priority_queue, stack
    {
        std::queue<std::string> q;
        q.push("a"); q.push("b"); q.emplace("c");
        std::string got;
        while (!q.empty()) { got += q.front(); q.pop(); }
        std::priority_queue<int> pq;
        for (int v : {4, 1, 8, 3, 9, 2}) pq.push(v);
        std::string pqs;
        while (!pq.empty()) { pqs += std::to_string(pq.top()); pq.pop(); }
        std::priority_queue<int, std::vector<int>, std::greater<int>> mq;
        for (int v : {4, 1, 8}) mq.push(v);
        std::stack<int> st;
        for (int i = 0; i < 4; i++) st.push(i);
        std::string sts;
        while (!st.empty()) { sts += std::to_string(st.top()); st.pop(); }
        check("queue_stack", got == "abc" && pqs == "984321" && mq.top() == 1 && sts == "3210");
    }
    // tuple
    {
        auto t = std::make_tuple(1, std::string("two"), 3.5);
        int a; std::string b; double c;
        std::tie(a, b, c) = t;
        auto [x, y, z] = t;
        auto cat = std::tuple_cat(t, std::make_tuple('q'));
        int sum = std::apply([](int p, const std::string& s, double d) { return p + (int)s.size() + (int)d; }, t);
        bool ok = a == 1 && b == "two" && c == 3.5 && x == 1 && y == "two" && z == 3.5 &&
                  std::get<3>(cat) == 'q' && std::tuple_size<decltype(cat)>::value == 4 &&
                  std::get<std::string>(t) == "two" && sum == 7 &&
                  std::make_tuple(1, 2) < std::make_tuple(1, 3) && std::make_tuple(1, 2) == std::make_tuple(1, 2);
        std::tie(std::ignore, b, std::ignore) = std::make_tuple(9, std::string("ig"), 0.0);
        check("tuple", ok && b == "ig");
    }
    // algorithms
    {
        std::vector<int> v(20);
        std::iota(v.begin(), v.end(), 0);
        std::rotate(v.begin(), v.begin() + 5, v.end());
        bool ok = v[0] == 5 && v[15] == 0;
        std::sort(v.begin(), v.end());
        std::vector<int> p = {1, 2, 3};
        int perms = 1;
        while (std::next_permutation(p.begin(), p.end())) perms++;
        ok = ok && perms == 6 && join(p) == "1,2,3";
        std::vector<int> h = {3, 1, 4, 1, 5, 9, 2, 6};
        std::make_heap(h.begin(), h.end());
        ok = ok && h.front() == 9 && std::is_heap(h.begin(), h.end());
        std::sort_heap(h.begin(), h.end());
        ok = ok && std::is_sorted(h.begin(), h.end());
        std::vector<int> n = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0};
        std::nth_element(n.begin(), n.begin() + 4, n.end());
        ok = ok && n[4] == 4;
        std::partial_sort(n.begin(), n.begin() + 3, n.end());
        ok = ok && n[0] == 0 && n[1] == 1 && n[2] == 2;
        std::vector<int> a = {1, 3, 5, 7}, b = {3, 4, 5}, out;
        std::set_intersection(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
        ok = ok && join(out) == "3,5";
        out.clear();
        std::set_union(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
        ok = ok && join(out) == "1,3,4,5,7";
        out.clear();
        std::merge(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
        ok = ok && join(out) == "1,3,3,4,5,5,7";
        auto er = std::equal_range(out.begin(), out.end(), 5);
        ok = ok && er.second - er.first == 2;
        auto mm = std::minmax_element(out.begin(), out.end());
        ok = ok && *mm.first == 1 && *mm.second == 7;
        std::vector<int> pv = {1, 2, 3, 4, 5, 6};
        auto pp = std::stable_partition(pv.begin(), pv.end(), [](int x) { return x % 2 == 0; });
        ok = ok && join(pv) == "2,4,6,1,3,5" && pp - pv.begin() == 3;
        ok = ok && std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
        // stable_sort on a large range keeps equal keys in order
        std::vector<Key> ks;
        unsigned r = 12345;
        for (int i = 0; i < 5000; i++) { r = r * 1103515245 + 12345; ks.push_back({(int)(r >> 16) % 50, i}); }
        std::stable_sort(ks.begin(), ks.end(), [](const Key& x, const Key& y) { return x.k < y.k; });
        bool stable = true;
        for (size_t i = 1; i < ks.size(); i++)
            if (ks[i - 1].k > ks[i].k || (ks[i - 1].k == ks[i].k && ks[i - 1].order > ks[i].order)) stable = false;
        check("algorithms", ok && stable);
    }
    // printf float formatting (exact, as glibc prints it)
    {
        char b[256];
        snprintf(b, sizeof b, "%.3f|%e|%g|%g|%G|%.0f|%.0f|%#.0f|%+.2e|%010.3f|%-8.2g|",
                 3.14159, 12345.678, 0.0001, 1e-5, 1e20, 0.5, 1.5, 2.0, -1.0 / 3, -2.5, 100000.0);
        bool ok = !strcmp(b, "3.142|1.234568e+04|0.0001|1e-05|1E+20|0|2|2.|-3.33e-01|-00002.500|1e+05   |");
        snprintf(b, sizeof b, "%.20f|%.17g|%g|%f|%e", 0.1, 0.1, 1.0 / 0.0, -0.0, 5e-324);
        ok = ok && !strcmp(b, "0.10000000000000000555|0.10000000000000001|inf|-0.000000|4.940656e-324");
        snprintf(b, sizeof b, "%.0f", 1e22);
        ok = ok && !strcmp(b, "10000000000000000000000");
        if (!ok) std::cout << "got " << b << "\n";
        check("printf_float_exact", ok);
    }
    // ostream formatting
    {
        std::ostringstream o;
        o << std::setw(6) << 42 << '|' << std::left << std::setw(6) << "ab" << '|' << std::right
          << std::setfill('0') << std::setw(5) << -7 << '|' << std::setfill(' ') << std::internal
          << std::setw(6) << -7 << '|' << std::right << std::hex << 255 << '|' << std::showbase
          << std::uppercase << 255 << '|' << std::nouppercase << std::noshowbase << std::oct << 8
          << std::dec << '|' << std::boolalpha << true << '|' << std::noboolalpha << false << '|'
          << std::fixed << std::setprecision(2) << 3.14159 << '|' << std::scientific << 1234.5
          << '|' << std::defaultfloat << std::setprecision(6) << 0.1 << '|' << std::showpos << 5
          << '|' << std::noshowpos << std::hex << -1 << std::dec << '|' << 1e100 << '|';
        std::string want = "    42|ab    |000-7|-    7|ff|0XFF|10|true|0|3.14|1.23e+03|0.1|+5|ffffffff|1e+100|";
        if (o.str() != want) std::cout << "got  " << o.str() << "\n";
        check("ostream_format", o.str() == want);
    }
    // istream parsing from strings
    {
        std::istringstream in("  42 -17 3.5e2 hello 0x1F 077 true\nsecond line\nthird");
        int a, b; double d; std::string w; int hx, oc; bool t;
        in >> a >> b >> d >> w >> std::hex >> hx >> std::oct >> oc >> std::dec >> std::boolalpha >> t;
        std::string rest, l2, l3;
        std::getline(in, rest);
        std::getline(in, l2);
        std::getline(in, l3);
        bool ok = a == 42 && b == -17 && d == 350.0 && w == "hello" && hx == 31 && oc == 63 && t &&
                  rest.empty() && l2 == "second line" && l3 == "third" && in.eof() && !in.fail();
        std::getline(in, rest);
        ok = ok && in.fail();
        std::istringstream bad("12abc");
        int n = 0; std::string s;
        bad >> n >> s;
        ok = ok && n == 12 && s == "abc";
        std::istringstream bad2("xyz");
        bad2 >> n;
        ok = ok && bad2.fail() && n == 0;
        std::istringstream big("99999999999");
        big >> n;
        ok = ok && big.fail() && n == 2147483647;
        std::istringstream sum("1 2 3 4 5");
        int total = 0;
        for (int x; sum >> x;) total += x;
        ok = ok && total == 15 && sum.eof();
        std::istringstream chars("ab c");
        char c1, c2, c3;
        chars >> c1 >> c2 >> c3;
        ok = ok && c1 == 'a' && c2 == 'b' && c3 == 'c';
        std::istringstream q("\"a \\\"b\\\" c\" next");
        std::string qs, nx;
        q >> std::quoted(qs) >> nx;
        std::ostringstream qo;
        qo << std::quoted("say \"hi\"");
        ok = ok && qs == "a \"b\" c" && nx == "next" && qo.str() == "\"say \\\"hi\\\"\"";
        std::stringstream ss;
        ss << 12 << ' ' << 3.25;
        int i12; double f;
        ss >> i12 >> f;
        ok = ok && i12 == 12 && f == 3.25;
        std::istringstream pk("xy");
        ok = ok && pk.peek() == 'x' && pk.get() == 'x' && pk.get() == 'y' && pk.get() == EOF && pk.eof();
        check("istream_parse", ok);
    }
    // file streams
    {
        const char* path = "/tmp/cxx59.txt";
        {
            std::ofstream f(path);
            f << "alpha " << 1 << "\n" << std::fixed << std::setprecision(1) << 2.5 << "\n";
        }
        std::ifstream in(path);
        std::string w; int n; double d;
        in >> w >> n >> d;
        bool ok = in.is_open() && w == "alpha" && n == 1 && d == 2.5;
        in.close();
        { std::ofstream a(path, std::ios::app); a << "more\n"; }
        std::ifstream in2(path);
        std::string line, last;
        int lines = 0;
        while (std::getline(in2, line)) { lines++; last = line; }
        ok = ok && lines == 3 && last == "more";
        std::ifstream missing("/tmp/does-not-exist-59");
        ok = ok && !missing.is_open() && !missing;
        remove(path);
        check("fstream", ok);
    }
}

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

    tests59();

    std::cout << "CXXTEST-DONE fail=" << g_fail << std::endl;
    return g_fail ? 1 : 0;
}
