#include "simulation.hpp"

#include "warehouse.hpp"

#include <algorithm>
#include <iostream>
#include <syncstream>
#include <thread>

namespace {
using namespace std::chrono_literals;
constexpr std::array names{"light", "medium", "heavy"};

int randomInt(std::mt19937& random, int low, int high) {
    return std::uniform_int_distribution<int>(low, high)(random);
}

Config makeConfig(const Options& options) {
    if (options.demo) {
        return {3, 1, 4, 4, std::vector<int>(10, 1), 2, {2, 1}, 3, 1ms, options.verbose};
    }

    std::mt19937 random(options.seed);
    Config config{
        options.stress ? 250 : randomInt(random, 2, 250),
        options.stress ? 20 : randomInt(random, 1, 20),
        randomInt(random, 4, 40),
        randomInt(random, 4, 40),
        std::vector<int>(randomInt(random, 10, 500)),
        randomInt(random, 1, 10),
        std::vector<int>(randomInt(random, 2, 20)),
        randomInt(random, 3, 5),
        options.fast || options.stress ? 1ms : 1s,
        options.verbose,
    };
    for (auto& shelves : config.shelvesPerRack) {
        shelves = randomInt(random, 1, 6);
    }
    for (auto& places : config.sourceSlotsPerTable) {
        places = randomInt(random, 1, 3);
    }
    return config;
}

void printInventory(std::ostream& out, const Inventory& report, bool addresses) {
    for (auto product : report.requested) {
        auto i = index(product);
        out << names[i] << " accepted=" << report.accepted[i] << " storage=" << report.storage[i]
            << " packing=" << report.packing[i] << " sent=" << report.sent[i]
            << " receiving=" << report.receiving[i] << " transit=" << report.transit[i]
            << " loaded=" << report.loaded[i] << '\n';
        if (addresses) {
            for (const auto& [address, goods] : report.pallets) {
                if (goods.product == product) {
                    out << "  " << address.rack << '/' << address.shelf << '/' << address.place
                        << " quantity=" << goods.quantity << '\n';
                }
            }
        }
    }
}

void printOrderReport(std::ostream& out, const OrderReport& report, Duration unit) {
    out << "orders waiting=" << report.waiting << " packing=" << report.packing
        << " active=" << report.activelyPacking << " partially_sent=" << report.partiallySent
        << " sent=" << report.sent << '\n';
    out << "elapsed [" << (100 * unit).count() << ',' << (500 * unit).count() << ','
        << (1000 * unit).count() << "] ms:";
    for (int count : report.durationBuckets) {
        out << ' ' << count;
    }
    out << '\n';
}

void printRestRatio(std::ostream& out, const std::vector<LoaderStats>& loaders) {
    const auto resting = std::ranges::count_if(loaders, [](const auto& loader) {
        return loader.resting;
    });
    out << "resting=" << resting << '/' << loaders.size() << '\n';
}

void runManager(Warehouse& warehouse, const Config& config, int id, unsigned seed,
                bool reports, std::stop_token stop) {
    std::mt19937 random(seed);
    auto nextReport = Clock::now() + (config.unit == 1ms ? 300ms : 5s);
    std::future<Inventory> inventory;
    std::mutex timerMutex;
    std::condition_variable_any timer;
    while (!stop.stop_requested()) {
        if (inventory.valid() && inventory.wait_for(0ms) == std::future_status::ready) {
            try {
                auto report = inventory.get();
                if (config.verbose) {
                    std::osyncstream out(std::cout);
                    out << "manager=" << id + 1 << " inventory\n";
                    printInventory(out, report, true);
                }
            } catch (const std::runtime_error&) {
                return;
            }
        }
        switch (randomInt(random, 0, 3)) {
        case 0: {
            std::vector<Goods> manifest;
            const auto count = randomInt(random, 10, 100);
            for (int i = 0; i < count; ++i) {
                const auto product = products[randomInt(random, 0, 2)];
                manifest.push_back({product, randomInt(random, 1, capacity(product))});
            }
            warehouse.receive(std::move(manifest));
            break;
        }
        case 1:
            warehouse.newShippingTruck(randomInt(random, 0, config.cities - 1), randomInt(random, 10, 100));
            break;
        case 2: {
            const int city = randomInt(random, 0, config.cities - 1);
            Quantities quantities{randomInt(random, 0, 180), randomInt(random, 0, 60), randomInt(random, 1, 40)};
            const int limit = std::min(config.loaders, static_cast<int>(config.sourceSlotsPerTable.size()));
            warehouse.order(city, quantities, randomInt(random, 1, limit));
            break;
        }
        case 3:
            if (!inventory.valid()) {
                std::vector<Product> requested;
                for (auto product : products) {
                    if (randomInt(random, 0, 1)) {
                        requested.push_back(product);
                    }
                }
                if (requested.empty()) {
                    requested.push_back(products[randomInt(random, 0, 2)]);
                }
                inventory = warehouse.requestInventory(std::move(requested));
            }
            break;
        }

        if (reports && id == 0 && Clock::now() >= nextReport) {
            std::osyncstream out(std::cout);
            printOrderReport(out, warehouse.orderReport(), config.unit);
            printRestRatio(out, warehouse.loaderStats());
            nextReport = Clock::now() + (config.unit == 1ms ? 300ms : 5s);
        }
        auto delay = config.unit == 1ms ? Duration(randomInt(random, 10, 30))
                                        : Duration(std::chrono::seconds(randomInt(random, 1, 3)));
        std::unique_lock lock(timerMutex);
        timer.wait_for(lock, stop, delay, [] { return false; });
    }
}

bool runDemo(Warehouse& warehouse, std::stop_token stop) {
    std::vector<Goods> manifest(9, {Product::Heavy, 4});
    manifest.push_back({Product::Heavy, 3});
    auto deadline = Clock::now() + 10s;
    if (!warehouse.receive(std::move(manifest)) ||
        !warehouse.waitForProgress([](const auto& p) { return p.unloaded == 1; }, deadline, stop)) {
        return false;
    }

    auto inventory = warehouse.requestInventory({Product::Heavy});
    if (inventory.wait_until(deadline) != std::future_status::ready) {
        return false;
    }
    auto report = inventory.get();
    if (!report.balanced() || report.storage[index(Product::Heavy)] != 39) {
        return false;
    }
    {
        std::osyncstream out(std::cout);
        out << "Inventory after receiving\n";
        printInventory(out, report, true);
    }
    return warehouse.order(0, {0, 0, 39}, 1) &&
           warehouse.waitForProgress([](const auto& p) { return p.shippingRequeues == 1; }, deadline, stop) &&
           warehouse.newShippingTruck(0, 10) &&
           warehouse.waitForProgress([](const auto& p) { return p.completedOrders == 1; }, deadline, stop);
}
}

int simulate(const Options& options) {
    auto config = makeConfig(options);
    Warehouse warehouse(config);
    std::cout << "seed=" << options.seed << " loaders=" << config.loaders << " managers=" << config.managers
              << " time_unit_ms=" << config.unit.count() << " racks=" << config.shelvesPerRack.size()
              << " receiving_slots=" << config.receivingSlots << " shipping_slots=" << config.shippingSlots
              << " tables=" << config.sourceSlotsPerTable.size() << " terminals=" << config.storageTerminals
              << " cities=" << config.cities << '\n';

    std::mt19937 seeds(options.seed);
    std::vector<std::jthread> loaders;
    std::vector<std::jthread> managers;
    std::promise<bool> demo;
    auto demoResult = demo.get_future();
    auto shutdown = [&] {
        warehouse.close();
        for (auto& manager : managers) {
            manager.request_stop();
        }
        for (auto& loader : loaders) {
            loader.request_stop();
        }
        managers.clear();
        loaders.clear();
    };

    bool success = true;
    try {
        for (int i = 0; i < config.loaders; ++i) {
            loaders.emplace_back([&, i, seed = static_cast<unsigned>(seeds())](std::stop_token stop) {
                Loader loader(i, seed, config.unit);
                warehouse.run(loader, stop);
            });
        }
        if (options.demo) {
            managers.emplace_back([&](std::stop_token stop) {
                try {
                    demo.set_value(runDemo(warehouse, stop));
                } catch (...) {
                    demo.set_exception(std::current_exception());
                }
            });
            success = demoResult.get();
        } else {
            for (int i = 0; i < config.managers; ++i) {
                managers.emplace_back([&, i, seed = static_cast<unsigned>(seeds())](std::stop_token stop) {
                    runManager(warehouse, config, i, seed, options.reports, stop);
                });
            }
            auto runtime = options.seconds ? Duration(std::chrono::seconds(*options.seconds))
                                           : config.unit == 1ms ? 2500ms : 20s;
            std::this_thread::sleep_for(runtime);
        }
    } catch (...) {
        shutdown();
        throw;
    }
    shutdown();

    auto report = warehouse.inventory();
    auto progress = warehouse.progress();
    std::cout << "Final inventory\n";
    printInventory(std::cout, report, options.verbose);
    std::cout << "unloaded=" << progress.unloaded << " departed=" << progress.departed
              << " orders_completed=" << progress.completedOrders
              << " shipping_requeues=" << progress.shippingRequeues
              << " receiving_timeouts=" << progress.receivingTimeouts
              << " inventories=" << progress.inventories
              << " receiving_notifications=" << progress.arrivalsReceived
              << " shipping_notifications=" << progress.shippingEventsReceived
              << " balance=" << (report.balanced() ? "ok" : "broken") << '\n';

    if (options.reports) {
        printOrderReport(std::cout, warehouse.orderReport(), config.unit);
        const auto stats = warehouse.loaderStats();
        for (std::size_t i = 0; i < stats.size(); ++i) {
            const auto& loader = stats[i];
            std::cout << "loader=" << i + 1 << " unloading_tasks=" << loader.unloaded
                      << " packing_tasks=" << loader.orders << " inventory_tasks=" << loader.inventories
                      << " rest_ms=" << loader.rest.count() << '\n';
        }
    }
    return success && report.balanced() ? 0 : 1;
}
