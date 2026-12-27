// C++ on MOS with GCC: the standard library containers, iostream, exceptions and RTTI
#include <iostream>
#include <list>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <vector>

struct Shape {
    virtual ~Shape() {}
    virtual double area() const = 0;
};
struct Square : Shape {
    double s;
    explicit Square(double v) : s(v) {}
    double area() const override { return s * s; }
};

int main() {
    std::map<std::string, int> m{{"one", 1}, {"two", 2}};
    std::vector<int> v{3, 4, 5};
    std::list<std::string> l{"x", "y", "z"};
    int sum = 0;
    for (int x : v) sum += x;
    std::string s = "hello";
    s += " g++";
    std::ostringstream os;
    os << s << " map=" << m["two"] << " sum=" << sum << " list=" << l.size();
    std::cout << os.str() << std::endl;
    try {
        throw std::runtime_error("boom");
    } catch (const std::exception& e) {
        std::cout << "caught " << e.what() << std::endl;
    }
    std::unique_ptr<Shape> p(new Square(3));
    std::cout << "area " << p->area() << " rtti " << (dynamic_cast<Square*>(p.get()) != nullptr)
              << (typeid(*p) == typeid(Square)) << std::endl;
    return 0;
}
