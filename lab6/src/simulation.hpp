#pragma once

#include <optional>

struct Options {
    unsigned seed;
    bool demo{};
    bool fast{};
    bool stress{};
    bool verbose{};
    bool reports{};
    std::optional<int> seconds;
};

int simulate(const Options& options);
