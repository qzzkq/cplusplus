#include "warehouse.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>

using namespace std::chrono_literals;

namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

struct Scenario {
    Warehouse warehouse;
    std::vector<std::jthread> workers;

    explicit Scenario(int loaders, int tables = 6)
        : warehouse({loaders, 1, 4, 4, std::vector<int>(10, 1), 2, std::vector<int>(tables, 2),
                     3, 1ms, false}) {
        for (int id = 0; id < loaders; ++id) {
            workers.emplace_back([this, id](std::stop_token stop) {
                Loader loader(id, static_cast<unsigned>(17 + id), 1ms);
                warehouse.run(loader, stop);
            });
        }
    }

    ~Scenario() {
        warehouse.close();
    }

    bool wait(bool (*predicate)(const Progress&)) {
        return warehouse.waitForProgress(predicate, Clock::now() + 6s, {});
    }
};

void fullStorage() {
    Scenario scenario(6);
    auto& warehouse = scenario.warehouse;
    require(warehouse.receive(std::vector<Goods>(100, {Product::Heavy, 4})), "first arrival");
    require(scenario.wait([](const auto& progress) { return progress.unloaded == 1; }),
            "all 100 storage places fill up");
    require(warehouse.receive(std::vector<Goods>(10, {Product::Heavy, 4})), "second arrival");
    require(scenario.wait([](const auto& progress) { return progress.receivingTimeouts == 10; }),
            "each scanned pallet reaches the transfer timeout");
    auto inventory = warehouse.requestInventory({Product::Heavy});
    require(inventory.wait_for(2s) == std::future_status::ready, "inventory completes during a blocked unloading");
    auto report = inventory.get();
    const auto heavy = index(Product::Heavy);
    require(report.accepted[heavy] == 440 && report.storage[heavy] == 400 && report.receiving[heavy] == 40 &&
                report.pallets.size() == 100 && report.balanced(), "report includes the ten rolled-back pallets");

    require(warehouse.newShippingTruck(0, 10), "outbound arrival");
    require(warehouse.order(0, {0, 0, 40}, 4), "order frees room for blocked pallets");
    require(scenario.wait([](const auto& progress) {
        return progress.unloaded == 2 && progress.completedOrders == 1;
    }), "all blocked pallets eventually unload");
    report = warehouse.inventory();
    require(report.accepted[heavy] == 440 && report.storage[heavy] == 400 && report.sent[heavy] == 40 &&
                report.balanced(), "retry does not double-count scanned units or overbook storage");
    require(warehouse.progress().inventories == 1, "inventory completed once");
}

void shippingSlotReuse() {
    Scenario scenario(10);
    auto& warehouse = scenario.warehouse;
    require(warehouse.receive(std::vector<Goods>(11, {Product::Heavy, 4})), "arrival with eleven pallets");
    require(scenario.wait([](const auto& progress) { return progress.unloaded == 1; }), "inbound completed");
    require(warehouse.newShippingTruck(0, 10), "first outbound truck arrives");
    require(warehouse.order(0, {0, 0, 44}, 6), "one order split across eleven pallets");
    require(scenario.wait([](const auto& progress) { return progress.departed == 1; }),
            "first ten pallets depart");
    auto report = warehouse.inventory();
    const auto heavy = index(Product::Heavy);
    require(report.sent[heavy] == 40 && warehouse.progress().completedOrders == 0 && report.balanced(),
            "a vehicle departure is not the final completion when one pallet is still waiting");

    require(warehouse.newShippingTruck(0, 10), "another truck occupies the vacated slot");
    auto deadline = Clock::now() + 6s;
    while (report.loaded[heavy] != 4 && Clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
        report = warehouse.inventory();
    }
    require(report.loaded[heavy] == 4 && report.sent[heavy] == 40 && report.balanced(),
            "the last pallet follows the new truck ID and stays loaded until its departure");
    require(warehouse.progress().departed == 1, "a partly filled truck stays in the dock");
}

void shutdown() {
    Warehouse warehouse({2, 1, 4, 4, std::vector<int>(10, 1), 2, {2, 1}, 3, 1ms, false});
    auto report = warehouse.requestInventory({Product::Light});
    warehouse.close();
    require(report.wait_for(10ms) == std::future_status::ready, "pending future resolves on shutdown");
    try {
        report.get();
    } catch (const std::runtime_error&) {
        require(warehouse.inventory().balanced(), "an empty warehouse is balanced");
        return;
    }
    throw std::runtime_error("an unclaimed report should be cancelled");
}

void blockedTables() {
    Scenario scenario(4, 2);
    auto& warehouse = scenario.warehouse;
    require(warehouse.receive(std::vector<Goods>(12, {Product::Heavy, 4})), "twelve source pallets arrive");
    require(scenario.wait([](const auto& progress) { return progress.unloaded == 1; }), "inbound completed");
    for (int i = 0; i < 4; ++i) {
        require(warehouse.newShippingTruck(0, 10), "every slot has a city A truck");
    }
    require(warehouse.order(1, {0, 0, 8}, 2), "city B needs two pallets");
    require(scenario.wait([](const auto& progress) { return progress.shippingRequeues == 2; }),
            "both B pallets wait on the tables");
    require(warehouse.order(0, {0, 0, 40}, 2), "city A shipment can vacate a slot");
    require(scenario.wait([](const auto& progress) { return progress.departed == 1; }),
            "both tables can accept a city A pallet beside the parked city B pallets");
    auto report = warehouse.inventory();
    require(report.packing[index(Product::Heavy)] == 8 && report.sent[index(Product::Heavy)] == 40 &&
                report.balanced(), "the parked pallets were preserved");
    require(warehouse.newShippingTruck(1, 10), "city B can use the freed dock slot");
}
}

int main(int argc, char** argv) {
    try {
        require(argc == 2, "one scenario name is required");
        std::string_view scenario = argv[1];
        if (scenario == "full_storage") {
            fullStorage();
        } else if (scenario == "shipping_slot_reuse") {
            shippingSlotReuse();
        } else if (scenario == "shutdown") {
            shutdown();
        } else if (scenario == "blocked_tables") {
            blockedTables();
        } else {
            throw std::runtime_error("unknown scenario");
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
