import std;
import storage.http.network;

namespace
{
    auto check(bool value, std::string_view message) -> void
    {
        if (!value) throw std::runtime_error{std::string{message}};
    }

    auto phones() -> void
    {
        check(network_is_phone("Apple Mobile Device Ethernet", "172.20.10.2"), "An iPhone");
        check(network_is_phone("Remote NDIS based Internet Sharing Device", "192.168.1.2"), "An Android phone");
        check(network_is_phone("Intel(R) Wi-Fi 6 AX201 160MHz", "172.20.10.5"), "The hotspot of an iPhone over Wi-Fi");
        check(!network_is_phone("Killer E2600 Gigabit Ethernet Controller", "140.116.1.2"), "A cable");
        check(!network_is_phone("Intel(R) Wi-Fi 6 AX201 160MHz", "192.168.1.5"), "A router");
        check(!network_is_phone("Killer E2600 Gigabit Ethernet Controller", "172.20.1.5"), "A similar address");
    }

    auto selection() -> void
    {
        const network_adapter_t cable{.index = 1, .metric = 35, .name = "cable", .address = "10.1.1.1", .hardware = true};
        const network_adapter_t wifi{.index = 2, .metric = 50, .name = "wifi", .address = "192.168.1.2", .hardware = true};
        const network_adapter_t phone{.index = 3, .metric = 25, .name = "phone", .address = "172.20.10.2", .hardware = true, .phone = true};
        const network_adapter_t vpn{.index = 4, .metric = 5, .name = "vpn", .address = "10.8.0.2"};
        std::vector<std::string> asked;
        const auto choose = [&](std::vector<network_adapter_t> adapters, std::uint32_t preferred, std::set<std::string> reachable)
        {
            asked.clear();
            const auto* chosen = network_select(adapters, preferred, [&](const auto& adapter)
            {
                asked.push_back(adapter.name);
                return reachable.contains(adapter.name);
            });
            return chosen ? chosen->name : std::string{};
        };
        check(choose({phone, wifi, cable}, 3, {"wifi", "cable"}) == "cable", "The cable comes before Wi-Fi and the phone");
        check(asked == std::vector<std::string>{"cable"}, "One working network is enough");
        check(choose({phone, wifi, cable}, 3, {"wifi"}) == "wifi", "A cable without internet");
        check(choose({phone, wifi, cable}, 3, {}) == "phone", "Nothing but the phone reaches Google");
        check(choose({phone}, 3, {}) == "phone", "There is only the phone");
        check(choose({phone, vpn}, 3, {"vpn"}) == "phone", "A VPN is no alternative");
        check(choose({phone, wifi, cable}, 1, {}) == "cable" && asked.empty(), "Windows prefers the cable: no question");
        check(choose({phone, wifi, cable}, 2, {"cable"}) == "wifi" && asked.empty(), "The choice between others is up to Windows");
        check(choose({phone, cable, vpn}, 4, {"cable"}).empty() && asked.empty(), "Nothing bypasses a VPN");
        check(choose({cable}, 9, {"cable"}).empty() && choose({}, 1, {}).empty(), "An unknown adapter is left to Windows");
    }
}

int main()
{
    try
    {
        phones();
        selection();
        check(network_state().index == 0, "Nothing is decided before the first connection");
        std::println("PASS: phones are recognized, and only serve when nothing else reaches Google");
        return 0;
    }
    catch (const std::exception& error)
    {
        std::println("FAILED: {}", error.what());
        return 1;
    }
}
