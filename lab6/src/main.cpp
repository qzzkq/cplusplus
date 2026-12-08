#include "simulation.hpp"

#include <charconv>
#include <exception>
#include <iostream>
#include <random>
#include <string_view>

namespace {
template<class Integer>
bool parse(std::string_view text, Integer& number) {
    auto result = std::from_chars(text.data(), text.data() + text.size(), number);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}

void usage(std::ostream& out) {
    out << "Usage: warehouse [--demo] [--fast|--stress] [--seed N]\n"
        << "                 [--seconds N] [--verbose] [--reports]\n"
        << "  --demo       Run a fixed scenario with one shipping retry and a full departure\n"
        << "  --fast       Use milliseconds for simulated loader actions\n"
        << "  --stress     Use milliseconds with 250 loaders and 20 managers\n"
        << "  --verbose    Print truck notifications and manager inventory reports\n"
        << "  --reports    Print order and loader performance reports\n";
}
}

int main(int argc, char** argv) {
    try {
        Options options{};
        std::optional<unsigned> seed;
        for (int i = 1; i < argc; ++i) {
            std::string_view flag(argv[i]);
            if (flag == "--help") {
                usage(std::cout);
                return 0;
            }
            if (flag == "--demo") {
                options.demo = true;
            } else if (flag == "--fast") {
                options.fast = true;
            } else if (flag == "--stress") {
                options.stress = true;
            } else if (flag == "--verbose") {
                options.verbose = true;
            } else if (flag == "--reports") {
                options.reports = true;
            } else if (flag == "--seed" && i + 1 < argc) {
                unsigned value;
                if (!parse(argv[++i], value)) {
                    std::cerr << "Invalid seed\n";
                    return 2;
                }
                seed = value;
            } else if (flag == "--seconds" && i + 1 < argc) {
                int value;
                if (!parse(argv[++i], value) || value <= 0) {
                    std::cerr << "Expected a positive duration\n";
                    return 2;
                }
                options.seconds = value;
            } else {
                usage(std::cerr);
                return 2;
            }
        }

        if (options.demo && (options.stress || options.seconds)) {
            std::cerr << "Use --demo on its own or with --seed, --fast, --verbose and --reports\n";
            return 2;
        }
        options.seed = seed ? *seed : std::random_device{}();
        return simulate(options);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
