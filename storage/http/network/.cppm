// Which network adapter carries the transfers
//
// Windows sends everything through the adapter it prefers. A phone that is plugged in while
// its hotspot is switched on becomes that adapter at once: connections that are open through
// the cable stop working, and new ones use the mobile network. Sockets are therefore tied to
// one adapter, and a phone only serves when nothing else reaches Google.
export module storage.http.network;

import std;

export
{
    struct network_adapter_t
    {
        std::uint32_t index{};
        std::uint32_t metric{};
        std::string name{};     // as Windows shows it
        std::string address{};  // IPv4
        bool hardware{};        // neither a VPN nor another virtual adapter
        bool phone{};           // shares the mobile network of a phone
    };
    auto network_is_phone(std::string_view description, std::string_view address) -> bool;
    // The adapter for all sockets if Windows prefers `preferred`. Nothing: Windows decides,
    // because a VPN is in use. `reachable` is only asked when there is a phone to avoid.
    auto network_select(const std::vector<network_adapter_t>& adapters, std::uint32_t preferred,
                        const std::function<bool(const network_adapter_t&)>& reachable)
        -> const network_adapter_t*;

    struct network_state_t
    {
        std::uint32_t index{};  // 0: not decided, or left to Windows
        std::string name{}, address{};
        std::string avoided{};  // the phone that Windows prefers
        bool phone{};           // nothing else reaches Google
        unsigned epoch{};       // counts the changes of the adapter
    };
    // The decision is made when the first connection to the internet is opened.
    auto network_state() -> network_state_t;
    // Also starts the decision, which takes a moment when there is a phone.
    auto network_avoid_phone_set(bool value) -> void;
    // Whether this adapter still has an address and a gateway.
    auto network_present(std::uint32_t index) -> bool;

    // Opens a socket for curl. `address` is the sockaddr it will be connected to.
    auto network_socket(int family, int type, int protocol, const void* address) noexcept -> std::uintptr_t;
    // The same for a socket that exists already. Returns its adapter, or 0 if Windows decides.
    auto network_pin(std::uintptr_t socket, const void* address) noexcept -> std::uint32_t;
}
