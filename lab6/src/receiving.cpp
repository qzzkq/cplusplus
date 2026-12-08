#include "warehouse.hpp"

#include <algorithm>
#include <cassert>

void Warehouse::StorageZone::adjustAvailability(const StoragePlace& place, int direction) {
    if (!place.away && place.reserved == 0 && place.unconfirmed == 0) {
        available[index(place.product)] += direction * place.quantity;
    }
}

std::vector<Warehouse::Placement> Warehouse::StorageZone::reserve(Goods goods) {
    std::vector<Placement> reservation;
    int remaining = goods.quantity;
    for (bool fillExisting : {true, false}) {
        for (std::size_t i = 0; i < places.size() && remaining > 0; ++i) {
            const auto& place = places[i];
            const bool occupied = place.quantity + place.reserved > 0;
            if (place.away || occupied != fillExisting || (occupied && place.product != goods.product)) {
                continue;
            }

            const int free = capacity(goods.product) - place.quantity - place.reserved;
            if (free > 0) {
                const int amount = std::min(free, remaining);
                reservation.push_back({i, amount});
                remaining -= amount;
            }
        }
    }

    if (remaining > 0) {
        return {};
    }
    for (const auto& entry : reservation) {
        auto& place = places[entry.place];
        adjustAvailability(place, -1);
        place.product = goods.product;
        place.reserved += entry.quantity;
    }
    return reservation;
}

void Warehouse::unload(Lock& lock, const Loader& loader, std::stop_token stop,
                       InboundTruck& truck, std::size_t palletIndex) {
    auto& pallet = truck.pallets[palletIndex];
    action(lock, loader, Action::TakeFromTruck);
    --truck.inside;
    changed_.notify_all();

    changed_.wait(lock, stop, [&] { return closed_ || !receiving_.terminals[truck.slot]; });
    if (stopping(stop)) {
        returnInbound(lock, loader, stop, truck, pallet);
        return;
    }
    receiving_.terminals[truck.slot] = true;
    action(lock, loader, Action::Scan);
    if (!pallet.scanned) {
        pallet.scanned = true;
        counts_.accepted[index(pallet.goods.product)] += pallet.goods.quantity;
        counts_.receiving[index(pallet.goods.product)] += pallet.goods.quantity;
    }
    receiving_.terminals[truck.slot] = false;
    changed_.notify_all();

    const auto deadline = Clock::now() + 5 * config_.unit;
    // Budget the simulated move duration before waiting for a placement. A
    // 5-unit move can start with an immediate reservation, regardless of timer jitter.
    const auto latestStart = deadline - loader.time(Action::Store);
    auto observed = storage_.spaceVersion;
    auto placement = stopping(stop) ? std::vector<Placement>{} : storage_.reserve(pallet.goods);

    while (placement.empty() && !stopping(stop) && Clock::now() < latestStart) {
        changed_.wait_until(lock, stop, latestStart, [&] {
            return closed_ || storage_.spaceVersion != observed;
        });
        if (stopping(stop) || Clock::now() > latestStart) {
            break;
        }
        observed = storage_.spaceVersion;
        placement = storage_.reserve(pallet.goods);
    }

    if (placement.empty()) {
        if (!stopping(stop)) {
            changed_.wait_until(lock, stop, deadline, [this] { return closed_; });
            pallet.waitingForSpace = observed;
            ++progress_.receivingTimeouts;
        }
        returnInbound(lock, loader, stop, truck, pallet);
        return;
    }
    receivePlaced(lock, loader, truck, pallet, placement);
}

void Warehouse::returnInbound(Lock& lock, const Loader& loader, std::stop_token stop,
                              InboundTruck& truck, InboundPallet& pallet) {
    changed_.wait(lock, stop, [&] { return closed_ || truck.inside < 3; });
    if (!stopping(stop)) {
        ++truck.inside;
        action(lock, loader, Action::TakeFromTruck);
        --truck.inside;
    }
    pallet.busy = false;
    --truck.active;
    if (truck.active == 0) {
        // Keep one task for the truck. Move it behind other ready work on the last return.
        auto job = std::ranges::find_if(jobs_, [&truck](const Job& item) {
            auto inbound = std::get_if<std::shared_ptr<InboundTruck>>(&item);
            return inbound && inbound->get() == &truck;
        });
        assert(job != jobs_.end());
        jobs_.splice(jobs_.end(), jobs_, job);
    }
    changed_.notify_all();
}

void Warehouse::receivePlaced(Lock& lock, const Loader& loader, InboundTruck& truck,
                               InboundPallet& pallet, const std::vector<Placement>& placement) {
    action(lock, loader, Action::Store);
    const auto product = index(pallet.goods.product);
    counts_.receiving[product] -= pallet.goods.quantity;
    counts_.storage[product] += pallet.goods.quantity;
    for (const auto& entry : placement) {
        auto& place = storage_.places[entry.place];
        place.reserved -= entry.quantity;
        place.quantity += entry.quantity;
        ++place.unconfirmed;
        assert(place.quantity + place.reserved <= capacity(place.product));
    }

    // Placement is already physical. Complete its terminal transaction even on shutdown.
    changed_.wait(lock, [this] { return storage_.freeTerminals > 0; });
    --storage_.freeTerminals;
    action(lock, loader, Action::ConfirmStorage);
    for (const auto& entry : placement) {
        auto& place = storage_.places[entry.place];
        --place.unconfirmed;
        storage_.adjustAvailability(place, 1);
    }
    ++storage_.freeTerminals;
    pallet.busy = false;
    pallet.stored = true;
    --truck.active;
    if (--truck.remaining == 0) {
        receiving_.trucks[truck.slot].reset();
        ++progress_.unloaded;
        ++loaderStats_[loader.id].unloaded;
    }
    changed_.notify_all();
}
