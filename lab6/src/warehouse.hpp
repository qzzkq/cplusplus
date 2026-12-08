#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <future>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stop_token>
#include <string>
#include <variant>
#include <vector>

using Clock = std::chrono::steady_clock;
using Duration = std::chrono::milliseconds;

enum class Product { Light, Medium, Heavy };
using Quantities = std::array<int, 3>;
constexpr std::array products{Product::Light, Product::Medium, Product::Heavy};

constexpr std::size_t index(Product product) { return static_cast<std::size_t>(product); }
constexpr int capacity(Product product) { return Quantities{100, 30, 4}[index(product)]; }

struct Goods {
    Product product;
    int quantity;
};

struct Address {
    int rack;
    int shelf;
    int place;
};

struct Config {
    int loaders;
    int managers;
    int receivingSlots;
    int shippingSlots;
    std::vector<int> shelvesPerRack;
    int storageTerminals;
    std::vector<int> sourceSlotsPerTable;
    int cities;
    Duration unit;
    bool verbose;
};

enum class Action {
    TakeFromTruck, Scan, Store, ConfirmStorage, Inventory, ReserveTable, TakeFromStorage,
    ConfirmPackingZone, ConfirmTable, PackUnit, Ready, ConfirmEmpty, ReturnToStorage,
    ConfirmReturn, ReleaseTable, CarryToShipping, LoadTruck, ConfirmLoading, Count
};

struct Loader {
    int id;
    std::mt19937 random;
    std::array<Duration, static_cast<std::size_t>(Action::Count)> times;
    Loader(int id, unsigned seed, Duration unit);
    Duration time(Action action) const { return times[static_cast<std::size_t>(action)]; }
};

struct Inventory {
    Quantities accepted{};
    Quantities receiving{};
    Quantities storage{};
    Quantities packing{};
    Quantities transit{};
    Quantities loaded{};
    Quantities sent{};
    std::vector<std::pair<Address, Goods>> pallets;
    std::vector<Product> requested;
    bool balanced() const;
};

struct Progress {
    int unloaded{};
    int departed{};
    int completedOrders{};
    int shippingRequeues{};
    int receivingTimeouts{};
    int inventories{};
    int arrivalsReceived{};
    int shippingEventsReceived{};
};

struct LoaderStats {
    int unloaded{};
    int orders{};
    int inventories{};
    bool resting{};
    Duration rest{};
};

struct OrderReport {
    int waiting{};
    int packing{};
    int activelyPacking{};
    int partiallySent{};
    int sent{};
    std::array<int, 4> durationBuckets{};
};

class Warehouse {
public:
    explicit Warehouse(Config config);

    bool receive(std::vector<Goods> manifest);
    bool newShippingTruck(int city, int places);
    bool order(int city, Quantities quantities, int maxLoaders);
    std::future<Inventory> requestInventory(std::vector<Product> requested);

    void run(Loader& loader, std::stop_token stop);
    void close();

    Inventory inventory() const;
    Progress progress() const;
    OrderReport orderReport() const;
    std::vector<LoaderStats> loaderStats() const;
    bool waitForProgress(bool (*predicate)(const Progress&), Clock::time_point deadline,
                         std::stop_token stop);

private:
    using Lock = std::unique_lock<std::mutex>;

    struct InboundPallet {
        Goods goods;
        bool scanned{};
        bool busy{};
        bool stored{};
        std::optional<unsigned> waitingForSpace;
    };
    struct InboundTruck {
        int id;
        std::size_t slot;
        std::vector<InboundPallet> pallets;
        int inside{};
        int active{};
        int remaining;
    };
    struct ReceivingDock {
        std::vector<std::shared_ptr<InboundTruck>> trucks;
        std::vector<bool> terminals;
    };

    struct StoragePlace {
        Address address;
        Product product{};
        int quantity{};
        int reserved{};
        int unconfirmed{};
        bool away{};
    };
    struct Placement {
        std::size_t place;
        int quantity;
    };
    struct StorageZone {
        std::vector<StoragePlace> places;
        int freeTerminals;
        unsigned spaceVersion{};
        Quantities available{};
        void adjustAvailability(const StoragePlace& place, int direction);
        std::vector<Placement> reserve(Goods goods);
    };

    enum class LoadState { Waiting, Assigned, Paused, Loaded, Sent };
    struct OrderPallet {
        Goods target;
        LoadState state{LoadState::Waiting};
        int packed{};
        bool ready{};
        std::optional<std::size_t> table;
        std::size_t outputSlot{};
    };
    struct Order {
        int id;
        int city;
        int maxLoaders;
        int active{};
        std::vector<OrderPallet> pallets;
        Clock::time_point created{Clock::now()};
        std::optional<Clock::time_point> completed;
        std::optional<unsigned> waitingForTable;
    };
    struct PackingTable {
        explicit PackingTable(int sourceCapacity) : sourceCapacity(sourceCapacity) {}
        int sourceCapacity;
        bool active{};
        std::vector<std::size_t> sources;
        std::array<bool, 2> output{};
    };
    struct PackingZone {
        std::vector<PackingTable> tables;
        unsigned tableVersion{};
        bool terminalBusy{};
    };

    struct Cargo {
        std::shared_ptr<Order> order;
        std::size_t pallet;
    };
    struct ShippingTruck {
        ShippingTruck(int id, std::size_t slot, int city, int places)
            : id(id), slot(slot), city(city), places(places) {}
        int id;
        std::size_t slot;
        int city;
        int places;
        bool loading{};
        bool departed{};
        std::deque<int> queue;
        std::vector<Cargo> cargo;
    };
    struct ShippingZone {
        std::vector<std::shared_ptr<ShippingTruck>> trucks;
    };

    struct InventoryRequest {
        std::vector<Product> requested;
        std::promise<Inventory> result;
    };
    using Job = std::variant<std::shared_ptr<InboundTruck>, std::shared_ptr<Order>,
                             std::shared_ptr<InventoryRequest>>;
    struct Assignment {
        Job job;
        std::size_t pallet{};
    };

    enum class EventKind { ReceivingArrival, ShippingArrival, ShippingDeparture };
    struct Event {
        EventKind kind;
        int truck;
        std::size_t slot;
        int city{};
        int places{};
        std::vector<Goods> manifest;
    };

    bool stopping(std::stop_token stop) const;
    void action(Lock& lock, const Loader& loader, Action action);
    void deliverEvents(Lock& lock, const Loader& loader);
    void publish(Event event);
    std::optional<Assignment> claim(const Loader& loader);
    void runInventory(Lock& lock, const Loader& loader, std::stop_token stop,
                      const std::shared_ptr<InventoryRequest>& request);
    Inventory snapshot(std::vector<Product> requested) const;

    void unload(Lock& lock, const Loader& loader, std::stop_token stop,
                InboundTruck& truck, std::size_t pallet);
    void returnInbound(Lock& lock, const Loader& loader, std::stop_token stop,
                       InboundTruck& truck, InboundPallet& pallet);
    void receivePlaced(Lock& lock, const Loader& loader, InboundTruck& truck,
                       InboundPallet& pallet, const std::vector<Placement>& placement);

    void pack(Lock& lock, Loader& loader, std::stop_token stop,
              const std::shared_ptr<Order>& order, std::size_t pallet);
    std::optional<std::size_t> tableFor(int city) const;
    void bringSources(Lock& lock, const Loader& loader, std::stop_token stop,
                      OrderPallet& pallet, PackingTable& table);
    void returnSources(Lock& lock, const Loader& loader, PackingTable& table, bool emptyOnly);
    void packingTerminal(Lock& lock, const Loader& loader, Action step);
    void ship(Lock& lock, Loader& loader, std::stop_token stop,
              const std::shared_ptr<Order>& order, std::size_t pallet);
    std::shared_ptr<ShippingTruck> truckFor(int city) const;
    void depart(ShippingTruck& truck);

    const Config config_;
    mutable std::mutex mutex_;
    std::condition_variable_any changed_;
    bool closed_{};
    int nextTruck_{1};
    int nextOrder_{1};
    ReceivingDock receiving_;
    StorageZone storage_;
    PackingZone packing_;
    ShippingZone shipping_;
    std::list<Job> jobs_;
    std::vector<std::shared_ptr<Order>> orders_;
    std::vector<std::deque<std::shared_ptr<const Event>>> events_;
    std::vector<std::optional<int>> packingOrder_;
    std::vector<LoaderStats> loaderStats_;
    Inventory counts_;
    Progress progress_;
};
