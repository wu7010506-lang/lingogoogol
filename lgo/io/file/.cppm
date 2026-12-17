export module lgo.io.file;

import std;

export namespace lgo
{
    constexpr inline std::ios_base::iostate file_exception_mask
    {
        std::ios_base::badbit |
        std::ios_base::failbit |
        std::ios_base::eofbit
    };

    auto utf8_path(std::string_view utf8) -> std::filesystem::path;
    auto path_utf8(const std::filesystem::path& path) -> std::string;
    auto path_generic_utf8(const std::filesystem::path& path) -> std::string;
    auto is_reparse_or_symlink(const std::filesystem::path& path, std::error_code& ec) -> bool;

    auto create_ofstream(const std::string& path, std::ios_base::openmode mode) -> std::ofstream;
    auto create_ofstream_destroy(const std::string& path) -> std::ofstream;
    auto create_ofstream_preserve(const std::string& path) -> std::ofstream;
    auto create_ifstream
    (
        const std::string& path,
        std::ios_base::openmode mode = std::ios_base::in | std::ios_base::binary
    )
    -> std::ifstream;
    auto create_fstream
    (
        const std::string& path,
        std::ios_base::openmode mode = std::ios_base::in | std::ios_base::out | std::ios_base::binary
    )
    -> std::fstream;
    
    auto get_file(const std::string& path) -> std::vector<unsigned char>;
    auto get_file_str(const std::string& path) -> std::string;
    auto get_logfile_path() -> std::string&;
    auto get_logfile_string() -> std::string&;
    auto log_file(const std::string& in) -> void;
    auto init_logfile(const std::string& path) -> bool;
    auto tab(std::uint32_t count) -> std::string;
    auto log_console(const std::string& in) -> void;

    template<typename t_in>
    auto log_ref_count(t_in in) -> void
    {
        in->AddRef();
        log_console(std::to_string(in->Release()));
        return;
    }
}
