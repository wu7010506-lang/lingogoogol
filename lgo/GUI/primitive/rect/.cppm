module;

#include <glm/glm.hpp>

export module lgo.GUI.primitive:rect;

import std;

import external.Vulkan;

import lgo.math.vec;
import lgo.GUI.misc;
import lgo.GUI.Vulkan;

import :engine_decl;

export namespace lgo
{
    class rect_primitive_t
    {
        // The engine refreshes normalized vertices after the logical window size changes.
        friend class engine_t;
    private:
        struct solid_vertex_t
        {
            alignas(16) glm::vec3 pos{};
            alignas(16) glm::vec3 color{};
        };

        struct texture_vertex_t
        {
            alignas(16) glm::vec3 pos{};
            alignas(4) glm::uint32_t texture_index{};
            alignas(8) glm::vec2 texcoord{};
            alignas(16) glm::vec3 color{};
        };

        struct vertex_slab_t
        {
            buffer_t buffer{};
            std::byte* mapped{};
            std::uint32_t next_slot{};
            std::vector<std::uint32_t> free_slots{};
        };

        constexpr static std::size_t vertex_slot_stride{ 256 };
        constexpr static std::size_t vertex_slab_slots{ 16384 };
        constexpr static std::uint32_t descriptor_pool_sets{ 4096 };

        static engine_t* m_engine;
        static bool m_gpu_ready;
        static descriptor_set_layout_t m_solid_descriptor_set_layout;
        static descriptor_set_layout_t m_texture_descriptor_set_layout;
        static pipeline_state_t m_solid_pipeline_state;
        static pipeline_state_t m_texture_pipeline_state;
        static vk::raii::Sampler m_sampler;
        static buffer_t m_cursor_vertices;
        static std::mutex m_allocator_mutex;
        static std::uint64_t m_gpu_epoch;
        static std::vector<vertex_slab_t> m_vertex_slabs;
        static std::vector<vk::raii::DescriptorPool> m_descriptor_pools;

        std::size_t m_slab_index{ std::numeric_limits<std::size_t>::max() };
        std::uint32_t m_slab_slot{};
        std::uint64_t m_instance_epoch{};
        std::size_t m_vertex_buffer_size{};

        pos_2D m_pos{};
        size_2D m_size{};
        float m_depth{};
        color_t m_color{};
        vk::raii::DescriptorSet m_descriptor_set{ nullptr };
        image_view_t* m_image_view{};
        pos_2D m_texture_pos{};
        size_2D m_texture_axis_x{};
        size_2D m_texture_axis_y{};
        mutable std::recursive_mutex m_mutex{};
        bool m_texture_enable{};
        bool m_vertex_dirty{};
        const pos_2D* m_clip_pos{};
        const size_2D* m_clip_size{};
        std::string m_name{};

        constexpr static std::size_t vertex_data_len{ 4 };

        auto release_gpu() noexcept -> void;
        auto create_gpu() -> void;
        auto create_vertex_buffer() -> void;
        auto upload_vertex_data() -> void;
        auto flush_vertex_if_dirty() -> void;
        // The vertices are uploaded by the next frame.
        auto vertex_changed() -> void;
        template<typename t_type>
        auto upload_vertex_data(const t_type& vertex_data) -> void;
    public:
        static auto init(engine_t* engine) -> void;
        static auto uninit() -> void;
        static auto shutdown() -> void;
        static auto render
        (
            const std::set<rect_primitive_t*>& rect,
            vk::raii::CommandBuffer& command_buffer, bool cursor_highlight = false
        )
        -> void;
        
        struct ctor_t
        {
            pos_2D pos{};
            size_2D size{};
            float depth{};
            pos_2D* clip_pos{};
            size_2D* clip_size{};
            color_t color{};
            image_view_t* image_view{};
            pos_2D texture_pos{};
            size_2D texture_axis_x{};
            size_2D texture_axis_y{};
            std::string name{};
        };
        rect_primitive_t() = default;
        rect_primitive_t(const ctor_t& ctor);
        rect_primitive_t(const rect_primitive_t&) = delete;
        auto operator=(const rect_primitive_t&) -> rect_primitive_t& = delete;
        ~rect_primitive_t();
        
        auto set_pos(pos_2D pos) -> void;
        auto set_size(size_2D size) -> void;
        // Reads both while drawing. After changing their values, call engine_t::redraw().
        auto set_clip(const pos_2D* pos, const size_2D* size) -> void
        {
            std::unique_lock lock{m_mutex};
            m_clip_pos = pos;
            m_clip_size = size;
        }
        auto set_color(color_t color) -> void;
        auto set_image_view(image_view_t& image_view) -> void;
        auto color_enable() -> void;
        auto texture_enable() -> void;
        auto inside(pos_2D pos) -> bool;
        auto log(std::uint32_t tab_count) const -> void;
    private:
        auto render(vk::raii::CommandBuffer& command_buffer) -> void;
    };
}
