#include "warehouse.hpp"

#include <algorithm>
#include <cassert>
#include <iostream>
#include <stdexcept>
#include <syncstream>
#include <thread>

namespace {
auto cancelled() {
    return std::make_exception_ptr(std::runtime_error("warehouse closed"));
}
}

Loader::Loader(int id, unsigned seed, Duration unit) : id(id), random(seed) {
    std::uniform_int_distribution<int> value(1, 5);
    for (auto& time : times) {
        time = value(random) * unit;
    }
}

bool Inventory::balanced() const {
    Quantities byAddress{};
    for (const auto& [address, goods] : pallets) {
        byAddress[index(goods.product)] += goods.quantity;
    }
    for (Product product : requested) {
        auto i = index(product);
        if (storage[i] != byAddress[i] ||
            accepted[i] != receiving[i] + storage[i] + packing[i] + transit[i] + loaded[i] + sent[i]) {
            return false;
        }
    }
    return true;
}

Warehouse::Warehouse(Config config)
    : config_(std::move(config)),
      receiving_{std::vector<std::shared_ptr<InboundTruck>>(config_.receivingSlots),
                 std::vector<bool>(config_.receivingSlots)},
      storage_{{}, config_.storageTerminals},
      shipping_{std::vector<std::shared_ptr<ShippingTruck>>(config_.shippingSlots)},
      events_(config_.loaders), packingOrder_(config_.loaders), loaderStats_(config_.loaders) {
    for (std::size_t rack = 0; rack < config_.shelvesPerRack.size(); ++rack) {
        for (int shelf = 1; shelf <= config_.shelvesPerRack[rack]; ++shelf) {
            for (int place = 1; place <= 10; ++place) {
                storage_.places.push_back({{static_cast<int>(rack) + 1, shelf, place}});
            }
        }
    }
    for (int slots : config_.sourceSlotsPerTable) {
        packing_.tables.emplace_back(slots);
    }
}

bool Warehouse::receive(std::vector<Goods> manifest) {
    std::lock_guard lock(mutex_);
    auto free = std::ranges::find(receiving_.trucks, nullptr);
    if (closed_ || free == receiving_.trucks.end()) {
        return false;
    }

    auto slot = static_cast<std::size_t>(free - receiving_.trucks.begin());
    auto truck = std::make_shared<InboundTruck>();
    truck->id = nextTruck_++;
    truck->slot = slot;
    truck->remaining = static_cast<int>(manifest.size());
    for (const auto& goods : manifest) {
        truck->pallets.push_back({goods, false, false, false, {}});
    }
    *free = truck;
    jobs_.emplace_back(truck);
    publish({EventKind::ReceivingArrival, truck->id, slot, 0,
             static_cast<int>(manifest.size()), std::move(manifest)});
    changed_.notify_all();
    return true;
}

bool Warehouse::newShippingTruck(int city, int places) {
    std::lock_guard lock(mutex_);
    auto free = std::ranges::find(shipping_.trucks, nullptr);
    if (closed_ || free == shipping_.trucks.end()) {
        return false;
    }

    auto slot = static_cast<std::size_t>(free - shipping_.trucks.begin());
    auto truck = std::make_shared<ShippingTruck>(nextTruck_++, slot, city, places);
    *free = truck;
    ++packing_.tableVersion;
    publish({EventKind::ShippingArrival, truck->id, slot, city, places, {}});
    changed_.notify_all();
    return true;
}

bool Warehouse::order(int city, Quantities quantities, int maxLoaders) {
    std::lock_guard lock(mutex_);
    if (closed_) {
        return false;
    }

    auto order = std::make_shared<Order>();
    order->id = nextOrder_++;
    order->city = city;
    order->maxLoaders = maxLoaders;
    for (Product product : products) {
        int remaining = quantities[index(product)];
        while (remaining > 0) {
            const int size = std::min(capacity(product), remaining);
            order->pallets.push_back({{product, size}, LoadState::Waiting, 0, false, {}});
            remaining -= size;
        }
    }
    orders_.push_back(order);
    jobs_.emplace_back(std::move(order));
    changed_.notify_all();
    return true;
}

std::future<Inventory> Warehouse::requestInventory(std::vector<Product> requested) {
    auto request = std::make_shared<InventoryRequest>();
    request->requested = std::move(requested);
    auto result = request->result.get_future();
    std::lock_guard lock(mutex_);
    if (closed_) {
        request->result.set_exception(cancelled());
    } else {
        jobs_.emplace_back(std::move(request));
        changed_.notify_all();
    }
    return result;
}

void Warehouse::close() {
    std::lock_guard lock(mutex_);
    closed_ = true;
    for (auto job = jobs_.begin(); job != jobs_.end();) {
        if (auto request = std::get_if<std::shared_ptr<InventoryRequest>>(&*job)) {
            (*request)->result.set_exception(cancelled());
            job = jobs_.erase(job);
        } else {
            ++job;
        }
    }
    changed_.notify_all();
}

bool Warehouse::stopping(std::stop_token stop) const {
    return closed_ || stop.stop_requested();
}

void Warehouse::publish(Event event) {
    auto message = std::make_shared<const Event>(std::move(event));
    for (std::size_t loader = 0; loader < events_.size(); ++loader) {
        if (message->kind == EventKind::ReceivingArrival || packingOrder_[loader]) {
            events_[loader].push_back(message);
        }
    }
}

void Warehouse::deliverEvents(Lock& lock, const Loader& loader) {
    if (events_[loader.id].empty()) {
        return;
    }
    std::deque<std::shared_ptr<const Event>> pending;
    pending.swap(events_[loader.id]);
    for (const auto& event : pending) {
        if (event->kind == EventKind::ReceivingArrival) {
            ++progress_.arrivalsReceived;
        } else {
            ++progress_.shippingEventsReceived;
        }
    }

    if (config_.verbose) {
        lock.unlock();
        for (const auto& event : pending) {
            std::osyncstream out(std::cout);
            out << "loader=" << loader.id + 1 << " truck=" << event->truck
                << " slot=" << event->slot + 1;
            if (event->kind == EventKind::ReceivingArrival) {
                out << " inbound pallets=" << event->places;
                for (const auto& goods : event->manifest) {
                    out << ' ' << index(goods.product) << '/' << goods.quantity;
                }
            } else if (event->kind == EventKind::ShippingArrival) {
                out << " outbound arrival city=" << event->city + 1 << " places=" << event->places;
            } else {
                out << " outbound departure";
            }
            out << '\n';
        }
        lock.lock();
    }
}

void Warehouse::action(Lock& lock, const Loader& loader, Action step) {
    deliverEvents(lock, loader);
    lock.unlock();
    std::this_thread::sleep_for(loader.time(step));
    lock.lock();
}

std::optional<Warehouse::Assignment> Warehouse::claim(const Loader& loader) {
    for (auto it = jobs_.begin(); it != jobs_.end(); ++it) {
        if (auto inbound = std::get_if<std::shared_ptr<InboundTruck>>(&*it)) {
            auto& truck = **inbound;
            if (truck.inside >= 3) {
                continue;
            }
            auto pallet = std::ranges::find_if(truck.pallets, [this](const auto& item) {
                return !item.busy && !item.stored &&
                       item.waitingForSpace != storage_.spaceVersion;
            });
            if (pallet != truck.pallets.end()) {
                pallet->busy = true;
                ++truck.inside;
                ++truck.active;
                Assignment assignment{*it, static_cast<std::size_t>(pallet - truck.pallets.begin())};
                jobs_.splice(jobs_.end(), jobs_, it);
                return assignment;
            }
        } else if (auto packing = std::get_if<std::shared_ptr<Order>>(&*it)) {
            auto& order = **packing;
            if (order.active >= order.maxLoaders) {
                continue;
            }
            auto ready = std::ranges::find_if(order.pallets, [&](const auto& item) {
                return item.state == LoadState::Paused && !packing_.tables[*item.table].active &&
                    (item.packed == item.target.quantity ? bool(truckFor(order.city))
                                                       : storage_.available[index(item.target.product)] > 0);
            });
            if (ready == order.pallets.end() && order.waitingForTable != packing_.tableVersion) {
                ready = std::ranges::find_if(order.pallets, [&](const auto& item) {
                    return item.state == LoadState::Waiting &&
                           storage_.available[index(item.target.product)] > 0;
                });
            }
            if (ready != order.pallets.end()) {
                ready->state = LoadState::Assigned;
                ++order.active;
                packingOrder_[loader.id] = order.id;
                Assignment assignment{*it, static_cast<std::size_t>(ready - order.pallets.begin())};
                jobs_.splice(jobs_.end(), jobs_, it);
                return assignment;
            }
        } else {
            Assignment assignment{*it};
            jobs_.erase(it);
            return assignment;
        }
    }
    return std::nullopt;
}

void Warehouse::run(Loader& loader, std::stop_token stop) {
    Lock lock(mutex_);
    while (!stopping(stop)) {
        deliverEvents(lock, loader);
        if (stopping(stop)) {
            break;
        }
        auto work = claim(loader);
        if (!work) {
            auto start = Clock::now();
            loaderStats_[loader.id].resting = true;
            // The assignment does not give a maximum duration for a whole order.
            auto rest = *std::ranges::max_element(loader.times);
            changed_.wait_until(lock, stop, start + rest, [this] { return closed_; });
            loaderStats_[loader.id].rest += std::chrono::duration_cast<Duration>(Clock::now() - start);
            loaderStats_[loader.id].resting = false;
            continue;
        }

        if (auto inbound = std::get_if<std::shared_ptr<InboundTruck>>(&work->job)) {
            unload(lock, loader, stop, **inbound, work->pallet);
            if ((*inbound)->remaining == 0) {
                jobs_.remove(work->job);
            }
        } else if (auto order = std::get_if<std::shared_ptr<Order>>(&work->job)) {
            pack(lock, loader, stop, *order, work->pallet);
            packingOrder_[loader.id].reset();
            if ((*order)->active == 0 && std::ranges::all_of((*order)->pallets, [](const auto& pallet) {
                    return pallet.state == LoadState::Loaded || pallet.state == LoadState::Sent;
                })) {
                ++loaderStats_[loader.id].orders;
                jobs_.remove(work->job);
            }
        } else {
            runInventory(lock, loader, stop, std::get<std::shared_ptr<InventoryRequest>>(work->job));
        }
    }
    deliverEvents(lock, loader);
}

void Warehouse::runInventory(Lock& lock, const Loader& loader, std::stop_token stop,
                             const std::shared_ptr<InventoryRequest>& request) {
    changed_.wait(lock, stop, [this] { return closed_ || storage_.freeTerminals > 0; });
    if (stopping(stop)) {
        request->result.set_exception(cancelled());
        return;
    }
    --storage_.freeTerminals;
    action(lock, loader, Action::Inventory);
    auto report = snapshot(request->requested);
    assert(report.balanced());
    ++storage_.freeTerminals;
    ++progress_.inventories;
    ++loaderStats_[loader.id].inventories;
    changed_.notify_all();
    lock.unlock();
    request->result.set_value(std::move(report));
    lock.lock();
}

Inventory Warehouse::snapshot(std::vector<Product> requested) const {
    Inventory result = counts_;
    result.requested = std::move(requested);
    for (const auto& place : storage_.places) {
        if (!place.away && place.quantity != 0 &&
            std::ranges::find(result.requested, place.product) != result.requested.end()) {
            result.pallets.push_back({place.address, {place.product, place.quantity}});
        }
    }
    return result;
}

Inventory Warehouse::inventory() const {
    std::lock_guard lock(mutex_);
    return snapshot({products.begin(), products.end()});
}

Progress Warehouse::progress() const {
    std::lock_guard lock(mutex_);
    return progress_;
}

bool Warehouse::waitForProgress(bool (*predicate)(const Progress&), Clock::time_point deadline,
                               std::stop_token stop) {
    Lock lock(mutex_);
    changed_.wait_until(lock, stop, deadline, [this, predicate] {
        return closed_ || predicate(progress_);
    });
    return predicate(progress_);
}

OrderReport Warehouse::orderReport() const {
    std::lock_guard lock(mutex_);
    OrderReport report;
    for (const auto& order : orders_) {
        if (order->completed) {
            ++report.sent;
            auto elapsed = *order->completed - order->created;
            auto bucket = elapsed < 100 * config_.unit ? 0
                        : elapsed < 500 * config_.unit ? 1
                        : elapsed < 1000 * config_.unit ? 2 : 3;
            ++report.durationBuckets[bucket];
            continue;
        }
        if (std::ranges::any_of(order->pallets, [](const auto& pallet) {
                return pallet.state == LoadState::Sent;
            })) {
            ++report.partiallySent;
        } else if (order->active > 0) {
            ++report.activelyPacking;
        } else if (std::ranges::any_of(order->pallets, [](const auto& pallet) {
                       return pallet.state != LoadState::Waiting || pallet.packed != 0;
                   })) {
            ++report.packing;
        } else {
            ++report.waiting;
        }
    }
    return report;
}

std::vector<LoaderStats> Warehouse::loaderStats() const {
    std::lock_guard lock(mutex_);
    return loaderStats_;
}
