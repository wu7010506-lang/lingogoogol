module;
#include <nlohmann/json.hpp>
#ifdef LGO_HAVE_ZSTD
#include <zstd.h>
#endif
module storage.encode;
import std;

namespace
{
    constexpr std::uint64_t content_size_max_base64{18750};
    constexpr std::size_t description_characters{25000};

    constexpr std::string_view text62_symbols{"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"};
    constexpr unsigned text62_long{60};  // the first ones stand for six bits
    // The worst case: five bits for every character.
    constexpr auto text62_size_max(std::size_t raw) -> std::size_t { return raw * 8 / 5 + 1; }

    struct text62_bits_t { std::uint8_t value{}, length{}; };
    constexpr auto text62_bits = []
    {
        std::array<text62_bits_t, 256> result{};
        for (unsigned i{}; i < text62_symbols.size(); ++i)
            result[static_cast<unsigned char>(text62_symbols[i])] = i < text62_long
                ? text62_bits_t{static_cast<std::uint8_t>(i), 6}
                : text62_bits_t{static_cast<std::uint8_t>(i - 30), 5};
        return result;
    }();
}

auto text62_encode(std::string_view raw) -> std::string
{
    std::string text;
    text.resize_and_overwrite(text62_size_max(raw.size()), [&](char* const begin, std::size_t)
    {
        auto* out = begin;
        std::uint64_t bits{};  // the next ones, starting at the highest
        unsigned count{};
        for (std::size_t next{}; next < raw.size() || count;)
        {
            while (count <= 56 && next < raw.size())
            {
                bits |= std::uint64_t{static_cast<unsigned char>(raw[next++])} << (56 - count);
                count += 8;
            }
            // Zeros follow the last bit.
            for (const unsigned enough = next < raw.size() ? 6 : 1; count >= enough;)
            {
                const auto value = static_cast<unsigned>(bits >> 58);
                const unsigned length = value < text62_long ? 6 : 5;
                *out++ = text62_symbols[value < text62_long ? value : 30 + value / 2];
                bits <<= length;
                count -= std::min(count, length);
            }
        }
        return static_cast<std::size_t>(out - begin);
    });
    return text;
}

auto text62_decode(std::string_view text, std::string_view rest) -> std::string
{
    std::string raw;
    raw.resize_and_overwrite((text.size() + rest.size()) * 6 / 8, [&](char* const begin, std::size_t)
    {
        auto* out = begin;
        std::uint32_t bits{};
        unsigned count{};
        for (const auto part : {text, rest})
            for (const char c : part)
            {
                const auto [value, length] = text62_bits[static_cast<unsigned char>(c)];
                if (!length) throw std::runtime_error{"Invalid character in content."};
                bits = bits << length | value;
                count += length;
                if (count < 8) continue;
                count -= 8;
                *out++ = static_cast<char>(bits >> count);
            }
        if (count > 5 || (bits & ((1U << count) - 1))) throw std::runtime_error{"Content is incomplete."};
        return static_cast<std::size_t>(out - begin);
    });
    return raw;
}

auto content_zstd_available() -> bool
{
#ifdef LGO_HAVE_ZSTD
    return true;
#else
    return false;
#endif
}

auto content_blob_encode(std::string raw, bool zstd,
                         nlohmann::json& name) -> std::string
{
    if (raw.size() > content_size_max_base64)
        throw std::runtime_error{"Content raw slice exceeds capacity."};
    for (const auto* key : {"c", "r", "e", "t"}) name.erase(key);
#ifdef LGO_HAVE_ZSTD
    if (zstd)
    {
        std::string compressed(ZSTD_compressBound(raw.size()), '\0');
        const auto size = ZSTD_compress(compressed.data(), compressed.size(), raw.data(), raw.size(), 3);
        if (ZSTD_isError(size)) throw std::runtime_error{ZSTD_getErrorName(size)};
        if (size < raw.size())
        {
            name["c"] = "zstd";
            name["r"] = raw.size();
            compressed.resize(size);
            raw = std::move(compressed);
        }
    }
#else
    (void)zstd; // New uploads ignore the unavailable option; tagged downloads fail explicitly.
#endif
    auto text = text62_encode(raw);
    name["e"] = "62";
    if (text.size() > description_characters)
    {
        name["t"] = text.substr(description_characters);
        text.resize(description_characters);
    }
    return text;
}

namespace
{
    auto byte_length(const nlohmann::json& name, const char* key, std::uint64_t limit) -> std::size_t
    {
        const auto& value = name.at(key);
        if (!value.is_number_unsigned() || value.get<std::uint64_t>() > limit)
            throw std::runtime_error{"Invalid content byte length."};
        return value.get<std::size_t>();
    }
}

auto content_blob_decode(const nlohmann::json& blob) -> std::string
{
    // Old saved responses may only contain description; absence means legacy.
    const auto name = blob.contains("name") ? nlohmann::json::parse(blob.at("name").get<std::string>())
                                            : nlohmann::json::object();
    const auto& content = blob.at("description").get_ref<const std::string&>();
    if (content.size() > description_characters) throw std::runtime_error{"Content character limit exceeded."};
    std::string raw;
    if (!name.contains("e")) raw = base64url_decode(content);
    else if (name.at("e") == "62")
    {
        const auto rest = name.value("t", "");
        if (!rest.empty() && content.size() != description_characters) throw std::runtime_error{"Content is incomplete."};
        if (rest.size() > text62_size_max(content_size_max_base64) - description_characters)
            throw std::runtime_error{"Content character limit exceeded."};
        raw = text62_decode(content, rest);
    }
    else throw std::runtime_error{"Unsupported content encoding."};
    if (raw.size() > content_size_max_base64) throw std::runtime_error{"Decoded content exceeds capacity."};
    if (!name.contains("c")) return raw;
    if (name.at("c") != "zstd") throw std::runtime_error{"Unknown content compression."};
    const auto size = byte_length(name, "r", content_size_max_base64);
#ifdef LGO_HAVE_ZSTD
    // Bound allocation, require one complete frame, reject trailing data and wrong output length.
    if (ZSTD_findFrameCompressedSize(raw.data(), raw.size()) != raw.size() ||
        ZSTD_getFrameContentSize(raw.data(), raw.size()) != size)
        throw std::runtime_error{"Invalid zstd content frame or size."};
    std::string output(size, '\0');
    const auto decoded = ZSTD_decompress(output.data(), output.size(), raw.data(), raw.size());
    if (ZSTD_isError(decoded) || decoded != size) throw std::runtime_error{"Invalid zstd content."};
    return output;
#else
    (void)size;
    throw std::runtime_error{"This build cannot decode zstd content; rebuild with zstd."};
#endif
}
