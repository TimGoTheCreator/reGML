#pragma once

#include "gl_common.hpp"
#include "gl_core.hpp"

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace regml::glmodern {

inline constexpr std::string_view SPRITE_VERTEX_SHADER =
    "#version 330 core\n"
    "layout (location = 0) in vec2 in_pos;\n"
    "layout (location = 1) in vec2 in_uv;\n"
    "layout (location = 2) in vec4 in_color;\n"
    "\n"
    "uniform mat4 u_projection;\n"
    "\n"
    "out vec2 v_uv;\n"
    "out vec4 v_color;\n"
    "\n"
    "void main() {\n"
    "    v_uv = in_uv;\n"
    "    v_color = in_color;\n"
    "    gl_Position = u_projection * vec4(in_pos, 0.0, 1.0);\n"
    "}\n";

inline constexpr std::string_view SPRITE_FRAGMENT_SHADER =
    "#version 330 core\n"
    "in vec2 v_uv;\n"
    "in vec4 v_color;\n"
    "\n"
    "uniform sampler2D u_texture;\n"
    "uniform int u_use_texture;\n"
    "uniform float u_alpha_ref;\n"
    "uniform int u_alpha_test;\n"
    "\n"
    "layout (location = 0) out vec4 frag_color;\n"
    "\n"
    "void main() {\n"
    "    vec4 col = v_color;\n"
    "    if (u_use_texture != 0) {\n"
    "        col *= texture(u_texture, v_uv);\n"
    "    }\n"
    "    if (u_alpha_test != 0 && col.a <= u_alpha_ref) {\n"
    "        discard;\n"
    "    }\n"
    "    frag_color = col;\n"
    "}\n";

class Shader {
public:
    enum class UniformType {
        Unknown = 0,
        Float,
        Vec2,
        Vec3,
        Vec4,
        Int,
        IVec2,
        IVec3,
        IVec4,
        Bool,
        Mat2,
        Mat3,
        Mat4,
        Sampler2D,
    };

    struct UniformInfo {
        std::string name;
        GLint location = -1;
        UniformType type = UniformType::Unknown;
        int sampler_slot = -1;
    };

    Shader() = default;
    ~Shader();

    Shader(const Shader&) = delete;
    Shader& operator=(const Shader&) = delete;

    Shader(Shader&& other) noexcept;
    Shader& operator=(Shader&& other) noexcept;

    bool init(std::string_view vertex_src, std::string_view fragment_src);
    bool init_gml(std::string_view vertex_src, std::string_view fragment_src);
    bool init_sprite_shader();
    static std::unique_ptr<Shader> create_sprite_shader();
    void destroy();

    void bind() const;
    static void unbind();

    static std::string translate_gml_vertex_shader(std::string_view source);
    static std::string translate_gml_fragment_shader(std::string_view source);

    GLint uniform_location(std::string_view name) const;
    GLint get_uniform(std::string_view name) const;
    int get_sampler_index(std::string_view name) const;
    UniformType uniform_type(GLint location) const noexcept;
    GLint attrib_location(std::string_view name) const;

    void set_mat4(std::string_view name, const Mat4& mat) const;
    void set_mat4(GLint location, const Mat4& mat) const;
    void set_mat4(std::string_view name, const float* values) const;
    void set_mat4(GLint location, const float* values) const;

    void set_int(std::string_view name, int value) const;
    void set_int(GLint location, int value) const;

    void set_float(std::string_view name, float value) const;
    void set_float(GLint location, float value) const;

    void set_vec4(std::string_view name, float x, float y, float z, float w) const;
    void set_vec4(GLint location, float x, float y, float z, float w) const;
    void set_vec4(std::string_view name, const float* values) const;
    void set_vec4(GLint location, const float* values) const;

    void apply_gm_builtins(const Mat4& projection, bool alpha_test = false, float alpha_ref = 0.0f) const;
    void set_uniform_f(GLint location, std::span<const float> values) const;
    void set_uniform_f(GLint location, std::span<const double> values) const;
    void set_uniform_i(GLint location, std::span<const int> values) const;
    void set_uniform_i(GLint location, std::span<const double> values) const;
    static void bind_texture_stage(int sampler_slot, GLuint texture_id);

    [[nodiscard]] GLuint program() const noexcept { return program_; }
    [[nodiscard]] bool is_valid() const noexcept { return program_ != 0; }
    [[nodiscard]] bool is_gml_shader() const noexcept { return is_gml_shader_; }
    [[nodiscard]] const std::vector<UniformInfo>& uniforms() const noexcept { return uniforms_; }
    [[nodiscard]] const std::string& error_log() const noexcept { return error_log_; }

private:
    GLuint program_ = 0;
    bool is_gml_shader_ = false;
    mutable std::unordered_map<std::string, GLint> uniform_cache_;
    std::vector<UniformInfo> uniforms_;
    std::unordered_map<GLint, UniformType> location_to_type_;
    std::unordered_map<std::string, int> sampler_slots_;
    GLint gm_matrices_loc_ = -1;
    GLint gm_base_texture_loc_ = -1;
    GLint gm_alpha_test_loc_ = -1;
    GLint gm_alpha_ref_loc_ = -1;
    GLint gm_fog_color_loc_ = -1;
    std::string error_log_;

    void discover_uniforms(std::string_view vertex_src, std::string_view fragment_src);
    static GLuint compile_stage(GLenum type, std::string_view source, std::string& error_log);
};

struct GmlShaderSource {
    std::string_view name;
    std::string_view glsl_es_vertex;
    std::string_view glsl_es_fragment;
    std::string_view glsl_vertex;
    std::string_view glsl_fragment;
};

class GmlShaderCache {
public:
    bool compile(int shader_id, const GmlShaderSource& source);
    [[nodiscard]] Shader* get(int shader_id) const noexcept;
    [[nodiscard]] bool is_compiled(int shader_id) const noexcept;
    [[nodiscard]] GLint get_uniform(int shader_id, std::string_view name) const;
    [[nodiscard]] int get_sampler_index(int shader_id, std::string_view name) const;
    [[nodiscard]] std::string_view error_log(int shader_id) const noexcept;
    void clear() noexcept;

private:
    struct Entry {
        std::unique_ptr<Shader> shader;
        bool attempted = false;
        bool compiled = false;
        std::string error_log;
    };

    std::unordered_map<int, Entry> entries_;
};

} // namespace regml::glmodern
