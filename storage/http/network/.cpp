module;

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>

module storage.http.network;

import std;

namespace
{
    using namespace std::chrono_literals;

    auto utf8(const wchar_t* text) -> std::string
    {
        const auto size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
        if (size <= 1) return {};
        std::string result(static_cast<std::size_t>(size), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), size, nullptr, nullptr);
        result.pop_back();
        return result;
    }

    // Loopback and the local network are reached as Windows sees fit.
    auto on_internet(const sockaddr& address) -> bool
    {
        if (address.sa_family == AF_INET)
        {
            const auto ip = ntohl(reinterpret_cast<const sockaddr_in&>(address).sin_addr.s_addr);
            const auto in = [ip](std::uint32_t net, int bits) { return (ip ^ net) >> (32 - bits) == 0; };
            return !in(0x7F000000, 8) && !in(0x0A000000, 8) && !in(0xAC100000, 12) &&
                   !in(0xC0A80000, 16) && !in(0xA9FE0000, 16);
        }
        return address.sa_family == AF_INET6 &&
               (reinterpret_cast<const sockaddr_in6&>(address).sin6_addr.s6_addr[0] & 0xE0) == 0x20;
    }

    auto tie(SOCKET socket, int family, DWORD index) -> void
    {
        // Unlike a bound address, this also keeps an open connection on its adapter when
        // the preferred route changes. IPv4 expects the index in network byte order.
        const DWORD value{family == AF_INET ? htonl(index) : index};
        ::setsockopt(socket, family == AF_INET ? static_cast<int>(IPPROTO_IP) : static_cast<int>(IPPROTO_IPV6),
                     family == AF_INET ? IP_UNICAST_IF : IPV6_UNICAST_IF,
                     reinterpret_cast<const char*>(&value), sizeof(value));
    }

    // Adapters with an address and a gateway.
    auto adapters_list() -> std::vector<network_adapter_t>
    {
        std::vector<network_adapter_t> result;
        std::vector<std::uint64_t> buffer;
        ULONG size{32768}, status{ERROR_BUFFER_OVERFLOW};
        for (int attempt{}; attempt < 4 && status == ERROR_BUFFER_OVERFLOW; ++attempt)
        {
            buffer.resize(size / sizeof(std::uint64_t) + 1);
            status = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST |
                GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr,
                reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
        }
        if (status != NO_ERROR) return result;
        for (const auto* entry = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data()); entry; entry = entry->Next)
        {
            if (entry->OperStatus != IfOperStatusUp || !entry->FirstGatewayAddress) continue;
            network_adapter_t adapter{.index = entry->IfIndex, .metric = entry->Ipv4Metric, .name = utf8(entry->FriendlyName)};
            for (const auto* own = entry->FirstUnicastAddress; own && adapter.address.empty(); own = own->Next)
            {
                const auto& address = reinterpret_cast<const sockaddr_in&>(*own->Address.lpSockaddr);
                if (address.sin_family != AF_INET || ntohl(address.sin_addr.s_addr) >> 16 == 0xA9FE) continue;
                char text[INET_ADDRSTRLEN]{};
                if (inet_ntop(AF_INET, &address.sin_addr, text, sizeof(text))) adapter.address = text;
            }
            if (adapter.address.empty()) continue;
            MIB_IF_ROW2 row{};
            row.InterfaceIndex = entry->IfIndex;
            adapter.hardware = GetIfEntry2(&row) == NO_ERROR && row.InterfaceAndOperStatusFlags.HardwareInterface;
            adapter.phone = network_is_phone(utf8(entry->Description), adapter.address);
            result.push_back(std::move(adapter));
        }
        return result;
    }

    // A cable may be connected to a network that does not lead anywhere.
    auto reaches_google(const network_adapter_t& adapter) -> bool
    {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* found{};
        if (::getaddrinfo("www.googleapis.com", "443", &hints, &found) != 0 || !found) return false;
        const std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> target{found, &::freeaddrinfo};
        for (int attempt{}; attempt < 2; ++attempt)
        {
            const auto socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (socket == INVALID_SOCKET) return false;
            tie(socket, AF_INET, adapter.index);
            u_long nonblocking{1};
            ::ioctlsocket(socket, static_cast<long>(FIONBIO), &nonblocking);
            ::connect(socket, target->ai_addr, static_cast<int>(target->ai_addrlen));
            WSAPOLLFD wait{.fd = socket, .events = POLLWRNORM};
            const bool connected = ::WSAPoll(&wait, 1, 3000) == 1 && (wait.revents & POLLWRNORM) &&
                                   !(wait.revents & (POLLERR | POLLHUP));
            ::closesocket(socket);
            if (connected) return true;
        }
        return false;
    }

    auto decide(const std::vector<network_adapter_t>& adapters, bool avoid_phone) -> network_state_t
    {
        network_state_t result;
        DWORD preferred{};
        if (GetBestInterface(htonl(0x08080808), &preferred) != NO_ERROR) return result;
        const auto* chosen = network_select(adapters, preferred,
            [avoid_phone](const auto& adapter) { return avoid_phone && reaches_google(adapter); });
        if (!chosen) return result;
        result.index = chosen->index;
        result.name = chosen->name;
        result.address = chosen->address;
        result.phone = chosen->phone;
        if (chosen->index != preferred)
            result.avoided = std::ranges::find(adapters, preferred, &network_adapter_t::index)->name;
        return result;
    }

    class watcher_t
    {
        std::mutex m_mutex;
        std::condition_variable m_changed, m_decided;
        network_state_t m_state;
        std::vector<std::uint32_t> m_present;
        bool m_known{}, m_stale{true}, m_avoid{true};

        auto stale() noexcept -> void
        {
            try { std::lock_guard lock{m_mutex}; m_stale = true; }
            catch (...) { return; }
            m_changed.notify_one();
        }
        static auto CALLBACK route_changed(void* self, MIB_IPFORWARD_ROW2*, MIB_NOTIFICATION_TYPE) -> void
        { static_cast<watcher_t*>(self)->stale(); }
        static auto CALLBACK address_changed(void* self, MIB_UNICASTIPADDRESS_ROW*, MIB_NOTIFICATION_TYPE) -> void
        { static_cast<watcher_t*>(self)->stale(); }

        auto watch() -> void
        {
            WSADATA data{};
            ::WSAStartup(MAKEWORD(2, 2), &data);
            HANDLE route{}, address{};
            NotifyRouteChange2(AF_INET, &route_changed, this, FALSE, &route);
            NotifyUnicastIpAddressChange(AF_INET, &address_changed, this, FALSE, &address);
            while (true)
            {
                bool avoid{};
                {
                    std::unique_lock lock{m_mutex};
                    // Events do not tell when the way to Google opens or closes behind an
                    // adapter. That only matters while there is a phone.
                    if (m_state.phone || !m_state.avoided.empty()) m_changed.wait_for(lock, 30s, [&] { return m_stale; });
                    else m_changed.wait(lock, [&] { return m_stale; });
                    m_stale = false;
                    avoid = m_avoid;
                }
                std::vector<std::uint32_t> present;
                network_state_t next;
                try
                {
                    const auto adapters = adapters_list();
                    for (const auto& adapter : adapters) present.push_back(adapter.index);
                    next = decide(adapters, avoid);
                }
                catch (...) {}
                {
                    std::lock_guard lock{m_mutex};
                    m_present = std::move(present);
                    next.epoch = m_state.epoch +
                        (m_known && (next.index != m_state.index || next.address != m_state.address));
                    m_state = std::move(next);
                    m_known = true;
                }
                m_decided.notify_all();
                // An adapter comes up in several steps.
                std::this_thread::sleep_for(500ms);
            }
        }

      public:
        // Never destroyed: callbacks may still arrive while the process ends.
        static auto instance() -> watcher_t& { static auto& self = *new watcher_t; return self; }
        static std::atomic_bool started;

        auto start() -> void
        {
            if (!started.exchange(true)) std::thread{[this] { watch(); }}.detach();
        }
        auto state(bool wait) -> network_state_t
        {
            std::unique_lock lock{m_mutex};
            if (wait) m_decided.wait_for(lock, 8s, [&] { return m_known; });
            return m_state;
        }
        auto present(std::uint32_t index) -> bool
        {
            std::lock_guard lock{m_mutex};
            return std::ranges::contains(m_present, index);
        }
        auto avoid_set(bool value) -> void
        {
            { std::lock_guard lock{m_mutex}; m_avoid = value; }
            stale();
        }
    };
    std::atomic_bool watcher_t::started{};
}

auto network_is_phone(std::string_view description, std::string_view address) -> bool
{
    // The driver for the cable of an iPhone, and of an Android phone or a stick with a SIM card.
    for (const std::string_view part : {"Apple Mobile Device", "Remote NDIS"})
        if (description.contains(part)) return true;
    // The subnets of hotspots: always on iOS, on Android before version 11.
    for (const std::string_view net : {"172.20.10.", "192.168.42.", "192.168.43."})
        if (address.starts_with(net)) return true;
    return false;
}

auto network_select(const std::vector<network_adapter_t>& adapters, std::uint32_t preferred,
                    const std::function<bool(const network_adapter_t&)>& reachable) -> const network_adapter_t*
{
    const auto current = std::ranges::find(adapters, preferred, &network_adapter_t::index);
    if (current == adapters.end()) return nullptr;
    if (!current->phone) return current->hardware ? &*current : nullptr;
    std::vector<const network_adapter_t*> others;
    for (const auto& adapter : adapters)
        if (adapter.hardware && !adapter.phone) others.push_back(&adapter);
    std::ranges::stable_sort(others, {}, &network_adapter_t::metric);
    const auto found = std::ranges::find_if(others, [&](const auto* adapter) { return reachable(*adapter); });
    return found == others.end() ? &*current : *found;
}

auto network_state() -> network_state_t
{
    return watcher_t::started ? watcher_t::instance().state(false) : network_state_t{};
}

auto network_avoid_phone_set(bool value) -> void
{
    watcher_t::instance().avoid_set(value);
    watcher_t::instance().start();
}

auto network_present(std::uint32_t index) -> bool
{
    return watcher_t::instance().present(index);
}

auto network_pin(std::uintptr_t socket, const void* address) noexcept -> std::uint32_t
{
    if (socket == INVALID_SOCKET || !address) return 0;
    try
    {
        const auto& target = *static_cast<const sockaddr*>(address);
        if (!on_internet(target)) return 0;
        auto& watcher = watcher_t::instance();
        watcher.start();
        const auto index = watcher.state(true).index;
        if (index) tie(static_cast<SOCKET>(socket), target.sa_family, index);
        return index;
    }
    catch (...) { return 0; }
}

auto network_socket(int family, int type, int protocol, const void* address) noexcept -> std::uintptr_t
{
    const auto socket = ::socket(family, type, protocol);
    network_pin(socket, address);
    return socket;
}
