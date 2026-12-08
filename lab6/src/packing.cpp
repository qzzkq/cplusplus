#include "warehouse.hpp"

#include <algorithm>
#include <cassert>

void Warehouse::packingTerminal(Lock& lock, const Loader& loader, Action step) {
    changed_.wait(lock, [this] { return !packing_.terminalBusy; });
    packing_.terminalBusy = true;
    action(lock, loader, step);
    packing_.terminalBusy = false;
    changed_.notify_all();
}

std::optional<std::size_t> Warehouse::tableFor(int city) const {
    std::optional<std::size_t> sharedTable;
    for (std::size_t i = 0; i < packing_.tables.size(); ++i) {
        const auto& table = packing_.tables[i];
        if (table.active) {
            continue;
        }
        auto occupied = std::ranges::count(table.output, true);
        if (occupied == 0) {
            return i;
        }
        if (occupied == 1) {
            sharedTable = i;
        }
    }

    // Keep the second position available for pallets that can leave the table.
    return sharedTable && truckFor(city) ? sharedTable : std::nullopt;
}

void Warehouse::pack(Lock& lock, Loader& loader, std::stop_token stop,
                     const std::shared_ptr<Order>& order, std::size_t palletIndex) {
    auto& pallet = order->pallets[palletIndex];
    bool newReservation = !pallet.table;
    if (!pallet.table) {
        auto freeTable = tableFor(order->city);
        auto deadline = Clock::now() + 5 * config_.unit;
        auto found = changed_.wait_until(lock, stop, deadline, [&] {
            freeTable = tableFor(order->city);
            return closed_ || freeTable.has_value();
        });
        if (!found || stopping(stop)) {
            pallet.state = LoadState::Waiting;
            if (--order->active == 0) {
                order->waitingForTable = packing_.tableVersion;
            }
            changed_.notify_all();
            return;
        }

        pallet.table = *freeTable;
        auto& table = packing_.tables[*freeTable];
        auto position = std::ranges::find(table.output, false);
        pallet.outputSlot = static_cast<std::size_t>(position - table.output.begin());
        *position = true;
    }

    auto& table = packing_.tables[*pallet.table];
    assert(!table.active && table.sources.empty());
    table.active = true;
    if (newReservation) {
        action(lock, loader, Action::ReserveTable);
    }
    while (pallet.packed < pallet.target.quantity && !stopping(stop)) {
        bringSources(lock, loader, stop, pallet, table);
        if (table.sources.empty() || stopping(stop)) {
            break;
        }
        for (auto source : table.sources) {
            auto& place = storage_.places[source];
            while (place.quantity > 0 && pallet.packed < pallet.target.quantity && !stopping(stop)) {
                action(lock, loader, Action::PackUnit);
                --place.quantity;
                ++pallet.packed;
            }
        }
        if (pallet.packed < pallet.target.quantity) {
            returnSources(lock, loader, table, true);
        }
    }

    if (pallet.packed == pallet.target.quantity && !pallet.ready && !stopping(stop)) {
        action(lock, loader, Action::Ready);
        pallet.ready = true;
    }
    returnSources(lock, loader, table, false);
    if (pallet.ready && !stopping(stop)) {
        ship(lock, loader, stop, order, palletIndex);
    }

    if (pallet.state == LoadState::Loaded || pallet.state == LoadState::Sent || pallet.packed == 0) {
        action(lock, loader, Action::ReleaseTable);
        table.output[pallet.outputSlot] = false;
        pallet.table.reset();
        if (pallet.state == LoadState::Assigned) {
            pallet.state = LoadState::Waiting;
        }
    } else {
        pallet.state = LoadState::Paused;
    }
    table.active = false;
    ++packing_.tableVersion;
    --order->active;
    changed_.notify_all();
}

void Warehouse::bringSources(Lock& lock, const Loader& loader, std::stop_token stop,
                             OrderPallet& pallet, PackingTable& table) {
    int stillNeeded = pallet.target.quantity - pallet.packed;
    for (auto source : table.sources) {
        stillNeeded -= storage_.places[source].quantity;
    }
    const auto product = index(pallet.target.product);
    while (stillNeeded > 0 && std::ssize(table.sources) < table.sourceCapacity &&
           storage_.available[product] > 0 && !stopping(stop)) {
        auto found = std::ranges::find_if(storage_.places, [&](const auto& place) {
            return place.product == pallet.target.product && place.quantity > 0 &&
                   !place.away && place.reserved == 0 && place.unconfirmed == 0;
        });
        assert(found != storage_.places.end());
        auto& place = *found;
        storage_.adjustAvailability(place, -1);
        // Keep the address reserved while a table owns this pallet.
        place.away = true;
        table.sources.push_back(static_cast<std::size_t>(found - storage_.places.begin()));
        stillNeeded -= place.quantity;
        counts_.storage[product] -= place.quantity;
        counts_.transit[product] += place.quantity;
        action(lock, loader, Action::TakeFromStorage);
        counts_.transit[product] -= place.quantity;
        counts_.packing[product] += place.quantity;
        packingTerminal(lock, loader, Action::ConfirmPackingZone);
        action(lock, loader, Action::ConfirmTable);
    }
}

void Warehouse::returnSources(Lock& lock, const Loader& loader, PackingTable& table, bool emptyOnly) {
    for (auto source = table.sources.begin(); source != table.sources.end();) {
        auto& place = storage_.places[*source];
        if (place.quantity == 0) {
            packingTerminal(lock, loader, Action::ConfirmEmpty);
            place.away = false;
        } else if (!emptyOnly) {
            const auto product = index(place.product);
            counts_.packing[product] -= place.quantity;
            counts_.transit[product] += place.quantity;
            action(lock, loader, Action::ReturnToStorage);
            counts_.transit[product] -= place.quantity;
            counts_.storage[product] += place.quantity;
            place.away = false;
            ++place.unconfirmed;
            packingTerminal(lock, loader, Action::ConfirmReturn);
            --place.unconfirmed;
            storage_.adjustAvailability(place, 1);
        } else {
            ++source;
            continue;
        }
        source = table.sources.erase(source);
        ++storage_.spaceVersion;
        changed_.notify_all();
    }
}

std::shared_ptr<Warehouse::ShippingTruck> Warehouse::truckFor(int city) const {
    std::shared_ptr<ShippingTruck> best;
    for (const auto& truck : shipping_.trucks) {
        if (truck && truck->city == city && std::ssize(truck->cargo) < truck->places &&
            (!best || truck->cargo.size() > best->cargo.size())) {
            best = truck;
        }
    }
    return best;
}

void Warehouse::ship(Lock& lock, Loader& loader, std::stop_token stop,
                     const std::shared_ptr<Order>& order, std::size_t palletIndex) {
    auto& pallet = order->pallets[palletIndex];
    auto product = index(pallet.target.product);
    counts_.packing[product] -= pallet.packed;
    counts_.transit[product] += pallet.packed;
    action(lock, loader, Action::CarryToShipping);

    int failedAttempts = 0;
    while (failedAttempts < 5 && !stopping(stop)) {
        auto truck = truckFor(order->city);
        if (!truck) {
            auto delay = std::uniform_int_distribution<int>(1, 5)(loader.random) * config_.unit;
            changed_.wait_until(lock, stop, Clock::now() + delay, [&] {
                return closed_ || truckFor(order->city) != nullptr;
            });
            if (!truckFor(order->city) && !stopping(stop)) {
                ++failedAttempts;
            }
            continue;
        }

        truck->queue.push_back(loader.id);
        changed_.wait(lock, stop, [&] {
            return closed_ || truck->departed || (!truck->loading && truck->queue.front() == loader.id);
        });
        if (stopping(stop) || truck->departed) {
            std::erase(truck->queue, loader.id);
            changed_.notify_all();
            continue;
        }

        truck->queue.pop_front();
        truck->loading = true;
        action(lock, loader, Action::LoadTruck);
        counts_.transit[product] -= pallet.packed;
        counts_.loaded[product] += pallet.packed;
        truck->cargo.push_back({order, palletIndex});
        pallet.state = LoadState::Loaded;
        action(lock, loader, Action::ConfirmLoading);
        truck->loading = false;
        if (std::ssize(truck->cargo) == truck->places) {
            depart(*truck);
        }
        changed_.notify_all();
        return;
    }

    action(lock, loader, Action::CarryToShipping);
    counts_.transit[product] -= pallet.packed;
    counts_.packing[product] += pallet.packed;
    if (failedAttempts == 5) {
        ++progress_.shippingRequeues;
    }
}

void Warehouse::depart(ShippingTruck& truck) {
    truck.departed = true;
    for (const auto& cargo : truck.cargo) {
        auto& order = *cargo.order;
        auto& pallet = order.pallets[cargo.pallet];
        const auto product = index(pallet.target.product);
        counts_.loaded[product] -= pallet.packed;
        counts_.sent[product] += pallet.packed;
        pallet.state = LoadState::Sent;
        if (!order.completed && std::ranges::all_of(order.pallets, [](const auto& item) {
                return item.state == LoadState::Sent;
            })) {
            order.completed = Clock::now();
            ++progress_.completedOrders;
        }
    }

    shipping_.trucks[truck.slot].reset();
    ++progress_.departed;
    publish({EventKind::ShippingDeparture, truck.id, truck.slot, truck.city, truck.places, {}});
}
