#include "shader.hpp"
#include <array>
#include <cctype>
#include <charconv>
#include <fstream>
#include <utility>
#if REGML_WIIU
#include "sprite_shader_gsh.hpp"
extern "C" void glWiiULoadShaderGroupGFD(unsigned int program, unsigned int index, const void *gfdData);
#endif

namespace regml::glmodern {

namespace {

constexpr Mat4 identity_mat4() noexcept {
    Mat4 res{};
    res.m[0] = 1.0f;
    res.m[5] = 1.0f;
    res.m[10] = 1.0f;
    res.m[15] = 1.0f;
    return res;
}

std::string translate_gml_stage(std::string_view source, bool fragment) {
    if (source.empty()) {
        return {};
    }

    // Find an existing #version directive at the start of a line (ignoring leading spaces).
    std::size_t version_line_start = std::string_view::npos;
    std::size_t version_line_end = 0;
    int version_num = 0;
    bool is_es = false;

    std::size_t pos = 0;
    while (pos < source.size()) {
        const std::size_t line_start = pos;
        std::size_t line_end = source.find('\n', pos);
        if (line_end == std::string_view::npos) {
            line_end = source.size();
        }
        std::string_view line = source.substr(line_start, line_end - line_start);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t' || line.front() == '\r')) {
            line.remove_prefix(1);
        }
        if (!line.empty() && !line.starts_with("//")) {
            if (line.starts_with("#version")) {
                version_line_start = line_start;
                version_line_end = (line_end < source.size()) ? line_end + 1 : line_end;
                std::string_view rest = line.substr(8);
                while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
                    rest.remove_prefix(1);
                }
                std::from_chars(rest.data(), rest.data() + rest.size(), version_num);
                is_es = rest.find("es") != std::string_view::npos;
            }
            break;
        }
        pos = (line_end < source.size()) ? line_end + 1 : line_end;
    }

    if (version_num >= 330 && !is_es) {
        return std::string(source);
    }

    std::string out;
    out.reserve(source.size() + 384);
    if (fragment) {
        out +=
            "#version 330 core\n"
            "#define varying in\n"
            "layout(location = 0) out vec4 gm_FragColor;\n"
            "#define gl_FragColor gm_FragColor\n"
            "#define texture2D texture\n"
            "#define textureCube texture\n"
            "#define texture2DProj textureProj\n"
            "#define texture2DLod textureLod\n"
            "#define texture2DProjLod textureProjLod\n"
            "#define texture2DLodEXT textureLod\n"
            "#define texture2DProjLodEXT textureProjLod\n"
            "#define textureCubeLodEXT textureLod\n"
            "#define texture2DGradEXT textureGrad\n"
            "#define texture2DProjGradEXT textureProjGrad\n"
            "#define textureCubeGradEXT textureGrad\n";
    } else {
        out +=
            "#version 330 core\n"
            "#define attribute in\n"
            "#define varying out\n"
            "#define texture2D texture\n"
            "#define textureCube texture\n"
            "#define texture2DProj textureProj\n"
            "#define texture2DLod textureLod\n"
            "#define texture2DProjLod textureProjLod\n";
    }

    if (version_line_start != std::string_view::npos) {
        out.append(source.substr(0, version_line_start));
        out.append(source.substr(version_line_end));
    } else {
        out.append(source);
    }
    return out;
}

Shader::UniformType parse_glsl_type(std::string_view token) noexcept {
    if (token == "float") return Shader::UniformType::Float;
    if (token == "vec2") return Shader::UniformType::Vec2;
    if (token == "vec3") return Shader::UniformType::Vec3;
    if (token == "vec4") return Shader::UniformType::Vec4;
    if (token == "int") return Shader::UniformType::Int;
    if (token == "ivec2") return Shader::UniformType::IVec2;
    if (token == "ivec3") return Shader::UniformType::IVec3;
    if (token == "ivec4") return Shader::UniformType::IVec4;
    if (token == "bool") return Shader::UniformType::Bool;
    if (token == "mat2") return Shader::UniformType::Mat2;
    if (token == "mat3") return Shader::UniformType::Mat3;
    if (token == "mat4") return Shader::UniformType::Mat4;
    if (token == "sampler2D") return Shader::UniformType::Sampler2D;
    return Shader::UniformType::Unknown;
}

bool is_ident_char(char ch) noexcept {
    const unsigned char uch = static_cast<unsigned char>(ch);
    return std::isalnum(uch) != 0 || ch == '_';
}

std::string strip_comments_and_preprocessor(std::string_view src) {
    std::string out;
    out.reserve(src.size());
    bool at_line_start = true;
    for (std::size_t i = 0; i < src.size(); ++i) {
        const char ch = src[i];
        if (ch == '/' && i + 1 < src.size() && src[i + 1] == '/') {
            while (i < src.size() && src[i] != '\n') {
                ++i;
            }
            out.push_back('\n');
            at_line_start = true;
            continue;
        }
        if (ch == '/' && i + 1 < src.size() && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/')) {
                if (src[i] == '\n') {
                    out.push_back('\n');
                }
                ++i;
            }
            if (i + 1 < src.size()) {
                ++i;
            }
            out.push_back(' ');
            continue;
        }
        if (at_line_start && ch == '#') {
            while (i < src.size() && src[i] != '\n') {
                ++i;
            }
            out.push_back('\n');
            at_line_start = true;
            continue;
        }
        if (ch == '\n') {
            at_line_start = true;
        } else if (ch != ' ' && ch != '\t' && ch != '\r') {
            at_line_start = false;
        }
        out.push_back(ch);
    }
    return out;
}

} // namespace

Shader::~Shader() {
    destroy();
}

Shader::Shader(Shader&& other) noexcept
    : program_(other.program_),
      is_gml_shader_(other.is_gml_shader_),
      uniform_cache_(std::move(other.uniform_cache_)),
      uniforms_(std::move(other.uniforms_)),
      location_to_type_(std::move(other.location_to_type_)),
      sampler_slots_(std::move(other.sampler_slots_)),
      gm_matrices_loc_(other.gm_matrices_loc_),
      gm_base_texture_loc_(other.gm_base_texture_loc_),
      gm_alpha_test_loc_(other.gm_alpha_test_loc_),
      gm_alpha_ref_loc_(other.gm_alpha_ref_loc_),
      gm_fog_color_loc_(other.gm_fog_color_loc_),
      error_log_(std::move(other.error_log_)) {
    other.program_ = 0;
    other.is_gml_shader_ = false;
    other.gm_matrices_loc_ = -1;
    other.gm_base_texture_loc_ = -1;
    other.gm_alpha_test_loc_ = -1;
    other.gm_alpha_ref_loc_ = -1;
    other.gm_fog_color_loc_ = -1;
}

Shader& Shader::operator=(Shader&& other) noexcept {
    if (this != &other) {
        destroy();
        program_ = other.program_;
        is_gml_shader_ = other.is_gml_shader_;
        uniform_cache_ = std::move(other.uniform_cache_);
        uniforms_ = std::move(other.uniforms_);
        location_to_type_ = std::move(other.location_to_type_);
        sampler_slots_ = std::move(other.sampler_slots_);
        gm_matrices_loc_ = other.gm_matrices_loc_;
        gm_base_texture_loc_ = other.gm_base_texture_loc_;
        gm_alpha_test_loc_ = other.gm_alpha_test_loc_;
        gm_alpha_ref_loc_ = other.gm_alpha_ref_loc_;
        gm_fog_color_loc_ = other.gm_fog_color_loc_;
        error_log_ = std::move(other.error_log_);
        other.program_ = 0;
        other.is_gml_shader_ = false;
        other.gm_matrices_loc_ = -1;
        other.gm_base_texture_loc_ = -1;
        other.gm_alpha_test_loc_ = -1;
        other.gm_alpha_ref_loc_ = -1;
        other.gm_fog_color_loc_ = -1;
    }
    return *this;
}

GLuint Shader::compile_stage(GLenum type, std::string_view source, std::string& error_log) {
    if (!glCreateShader) {
        error_log = "glCreateShader not loaded";
        return 0;
    }

    GLuint shader = glCreateShader(type);
    if (!shader) {
        error_log = "glCreateShader returned 0";
        return 0;
    }

    const GLchar* src = source.data();
    const GLint length = static_cast<GLint>(source.size());
#if REGML_WIIU
    {
        std::ofstream debug_log("/vol/external01/reGML/regml-init.log", std::ios::app);
        debug_log << "glCompileShader(type=" << type << " len=" << length << ")...\n";
        debug_log.flush();
    }
#endif
    glShaderSource(shader, 1, &src, &length);
    glCompileShader(shader);

    GLint compiled = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
#if REGML_WIIU
    {
        std::ofstream debug_log("/vol/external01/reGML/regml-init.log", std::ios::app);
        debug_log << "glGetShaderiv GL_COMPILE_STATUS=" << compiled << "\n";
        debug_log.flush();
    }
#endif
    if (!compiled) {
        GLint log_len = 0;
        glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &log_len);
        if (log_len > 0) {
            std::string log(static_cast<std::size_t>(log_len), '\0');
            glGetShaderInfoLog(shader, log_len, nullptr, log.data());
            error_log = std::move(log);
        } else {
            error_log = "Shader compile failed with empty info log";
        }
        glDeleteShader(shader);
        return 0;
    }

    return shader;
}

bool Shader::init(std::string_view vertex_src, std::string_view fragment_src) {
    destroy();

    std::string vert_err;
    GLuint vert = compile_stage(GL_VERTEX_SHADER, vertex_src, vert_err);
    if (!vert) {
        error_log_ = "Vertex compile error: " + vert_err;
        return false;
    }

    std::string frag_err;
    GLuint frag = compile_stage(GL_FRAGMENT_SHADER, fragment_src, frag_err);
    if (!frag) {
        error_log_ = "Fragment compile error: " + frag_err;
        glDeleteShader(vert);
        return false;
    }

    program_ = glCreateProgram();
    if (!program_) {
        error_log_ = "glCreateProgram failed";
        glDeleteShader(vert);
        glDeleteShader(frag);
        return false;
    }

    glAttachShader(program_, vert);
    glAttachShader(program_, frag);

    // Must match SpriteBatcher VAO attribute locations (plus GML shader names)
    glBindAttribLocation(program_, 0, "in_pos");
    glBindAttribLocation(program_, 0, "in_Position");
    glBindAttribLocation(program_, 1, "in_uv");
    glBindAttribLocation(program_, 1, "in_TextureCoord");
    glBindAttribLocation(program_, 1, "in_TexCoord");
    glBindAttribLocation(program_, 1, "in_TextureCoord0");
    glBindAttribLocation(program_, 2, "in_color");
    glBindAttribLocation(program_, 2, "in_Colour");
    glBindAttribLocation(program_, 2, "in_Color");
    glBindAttribLocation(program_, 2, "in_Colour0");
    glBindAttribLocation(program_, 2, "in_Color0");

    glLinkProgram(program_);

    glDetachShader(program_, vert);
    glDetachShader(program_, frag);
    glDeleteShader(vert);
    glDeleteShader(frag);

    GLint linked = 0;
    glGetProgramiv(program_, GL_LINK_STATUS, &linked);
    if (!linked) {
        GLint log_len = 0;
        glGetProgramiv(program_, GL_INFO_LOG_LENGTH, &log_len);
        if (log_len > 0) {
            std::string log(static_cast<std::size_t>(log_len), '\0');
            glGetProgramInfoLog(program_, log_len, nullptr, log.data());
            error_log_ = "Program link error: " + log;
        } else {
            error_log_ = "Program link failed with empty info log";
        }
        destroy();
        return false;
    }

    error_log_.clear();
#if REGML_WIIU
    {
        std::ofstream out("/vol/external01/reGML/regml-init.log", std::ios::app);
        GLint u_proj = glGetUniformLocation(program_, "u_projection");
        GLint u_tex = glGetUniformLocation(program_, "u_texture");
        GLint u_use = glGetUniformLocation(program_, "u_use_texture");
        GLint u_ref = glGetUniformLocation(program_, "u_alpha_ref");
        GLint u_test = glGetUniformLocation(program_, "u_alpha_test");
        out << "Sprite Shader loaded: u_proj=" << u_proj << " u_tex=" << u_tex
            << " u_use=" << u_use << " u_ref=" << u_ref << " u_test=" << u_test << "\n";
    }
#endif
    return true;
}

bool Shader::init_sprite_shader() {
#if REGML_WIIU
    destroy();
    program_ = glCreateProgram();
    if (!program_) {
        error_log_ = "glCreateProgram failed";
        return false;
    }
    glBindAttribLocation(program_, 0, "in_pos");
    glBindAttribLocation(program_, 1, "in_uv");
    glBindAttribLocation(program_, 2, "in_color");
    glWiiULoadShaderGroupGFD(program_, 0, SPRITE_SHADER_GSH);
    GLint linked = 0;
    glGetProgramiv(program_, GL_LINK_STATUS, &linked);
    if (!linked) {
        GLint log_len = 0;
        glGetProgramiv(program_, GL_INFO_LOG_LENGTH, &log_len);
        if (log_len > 0) {
            std::string log(static_cast<std::size_t>(log_len), '\0');
            glGetProgramInfoLog(program_, log_len, nullptr, log.data());
            error_log_ = "GFD Program load error: " + log;
        } else {
            error_log_ = "GFD Program load failed with empty info log";
        }
        destroy();
        return false;
    }
    error_log_.clear();
    {
        std::ofstream out("/vol/external01/reGML/regml-init.log", std::ios::app);
        GLint u_proj = glGetUniformLocation(program_, "u_projection");
        GLint u_tex = glGetUniformLocation(program_, "u_texture");
        GLint u_use = glGetUniformLocation(program_, "u_use_texture");
        GLint u_ref = glGetUniformLocation(program_, "u_alpha_ref");
        GLint u_test = glGetUniformLocation(program_, "u_alpha_test");
        out << "Sprite Shader loaded: u_proj=" << u_proj << " u_tex=" << u_tex
            << " u_use=" << u_use << " u_ref=" << u_ref << " u_test=" << u_test << "\n";
    }
    return true;
#else
    return init(SPRITE_VERTEX_SHADER, SPRITE_FRAGMENT_SHADER);
#endif
}

std::unique_ptr<Shader> Shader::create_sprite_shader() {
    auto shader = std::make_unique<Shader>();
    if (!shader->init_sprite_shader()) {
        return nullptr;
    }
    return shader;
}

void Shader::destroy() {
    if (program_ != 0) {
        if (glDeleteProgram) {
            glDeleteProgram(program_);
        }
        program_ = 0;
    }
    is_gml_shader_ = false;
    uniform_cache_.clear();
    uniforms_.clear();
    location_to_type_.clear();
    sampler_slots_.clear();
    gm_matrices_loc_ = -1;
    gm_base_texture_loc_ = -1;
    gm_alpha_test_loc_ = -1;
    gm_alpha_ref_loc_ = -1;
    gm_fog_color_loc_ = -1;
}

void Shader::bind() const {
    if (program_ != 0 && glUseProgram) {
        glUseProgram(program_);
    }
}

void Shader::unbind() {
    if (glUseProgram) {
        glUseProgram(0);
    }
}

GLint Shader::uniform_location(std::string_view name) const {
    if (program_ == 0 || !glGetUniformLocation) return -1;
    std::string key(name);
    auto it = uniform_cache_.find(key);
    if (it != uniform_cache_.end()) {
        return it->second;
    }
    GLint loc = glGetUniformLocation(program_, key.c_str());
    uniform_cache_.emplace(std::move(key), loc);
    return loc;
}

GLint Shader::attrib_location(std::string_view name) const {
    if (program_ == 0 || !glGetAttribLocation) return -1;
    std::string key(name);
    return glGetAttribLocation(program_, key.c_str());
}

void Shader::set_mat4(std::string_view name, const Mat4& mat) const {
    if (is_gml_shader_ && name == "u_projection") {
        if (gm_matrices_loc_ != -1 && glUniformMatrix4fv) {
            const std::array<Mat4, 5> matrices{
                identity_mat4(),
                mat,
                identity_mat4(),
                identity_mat4(),
                mat,
            };
            glUniformMatrix4fv(gm_matrices_loc_, 5, GL_FALSE, matrices[0].m.data());
        }
    }
    set_mat4(uniform_location(name), mat);
}

void Shader::set_mat4(GLint location, const Mat4& mat) const {
    if (location != -1 && glUniformMatrix4fv) {
        glUniformMatrix4fv(location, 1, GL_FALSE, mat.m.data());
    }
}

void Shader::set_mat4(std::string_view name, const float* values) const {
    set_mat4(uniform_location(name), values);
}

void Shader::set_mat4(GLint location, const float* values) const {
    if (location != -1 && values && glUniformMatrix4fv) {
        glUniformMatrix4fv(location, 1, GL_FALSE, values);
    }
}

void Shader::set_int(std::string_view name, int value) const {
    if (is_gml_shader_) {
        if (name == "u_texture" && gm_base_texture_loc_ != -1) {
            set_int(gm_base_texture_loc_, value);
        } else if (name == "u_alpha_test" && gm_alpha_test_loc_ != -1) {
            set_int(gm_alpha_test_loc_, value);
        }
    }
    set_int(uniform_location(name), value);
}

void Shader::set_int(GLint location, int value) const {
    if (location != -1 && glUniform1i) {
        glUniform1i(location, value);
    }
}

void Shader::set_float(std::string_view name, float value) const {
    if (is_gml_shader_ && name == "u_alpha_ref" && gm_alpha_ref_loc_ != -1) {
        set_float(gm_alpha_ref_loc_, value);
    }
    set_float(uniform_location(name), value);
}

void Shader::set_float(GLint location, float value) const {
    if (location != -1 && glUniform1f) {
        glUniform1f(location, value);
    }
}

void Shader::set_vec4(std::string_view name, float x, float y, float z, float w) const {
    set_vec4(uniform_location(name), x, y, z, w);
}

void Shader::set_vec4(GLint location, float x, float y, float z, float w) const {
    if (location != -1 && glUniform4f) {
        glUniform4f(location, x, y, z, w);
    }
}

void Shader::set_vec4(std::string_view name, const float* values) const {
    set_vec4(uniform_location(name), values);
}

void Shader::set_vec4(GLint location, const float* values) const {
    if (location != -1 && values && glUniform4fv) {
        glUniform4fv(location, 1, values);
    }
}

std::string Shader::translate_gml_vertex_shader(std::string_view source) {
    return translate_gml_stage(source, false);
}

std::string Shader::translate_gml_fragment_shader(std::string_view source) {
    return translate_gml_stage(source, true);
}

bool Shader::init_gml(std::string_view vertex_src, std::string_view fragment_src) {
    if (vertex_src.empty() || fragment_src.empty()) {
        destroy();
        error_log_ = "Empty GML shader source";
        return false;
    }

    const std::string translated_vert = translate_gml_vertex_shader(vertex_src);
    const std::string translated_frag = translate_gml_fragment_shader(fragment_src);
    if (!init(translated_vert, translated_frag)) {
        return false;
    }

    is_gml_shader_ = true;
    discover_uniforms(translated_vert, translated_frag);
    return true;
}

void Shader::discover_uniforms(std::string_view vertex_src, std::string_view fragment_src) {
    uniforms_.clear();
    location_to_type_.clear();
    sampler_slots_.clear();

    int next_sampler_slot = 1; // Slot 0 is reserved for gm_BaseTexture / u_texture.
    bool bound_program = false;

    const auto add_uniform = [&](std::string_view name, UniformType type) {
        if (name.empty() || sampler_slots_.contains(std::string(name))) {
            return;
        }
        for (const auto& existing : uniforms_) {
            if (existing.name == name) {
                return;
            }
        }

        const GLint loc = get_uniform(name);
        UniformInfo info;
        info.name = std::string(name);
        info.location = loc;
        info.type = type;

        if (type == UniformType::Sampler2D) {
            const int slot = (name == "gm_BaseTexture" || name == "u_texture") ? 0 : next_sampler_slot++;
            info.sampler_slot = slot;
            sampler_slots_.emplace(info.name, slot);
            if (loc != -1 && glUniform1i) {
                if (!bound_program) {
                    bind();
                    bound_program = true;
                }
                glUniform1i(loc, slot);
            }
        }

        if (loc != -1) {
            location_to_type_.try_emplace(loc, type);
        }
        uniforms_.push_back(std::move(info));
    };

    const auto scan_source = [&](std::string_view src) {
        const std::string cleaned = strip_comments_and_preprocessor(src);
        std::size_t pos = 0;
        while (pos < cleaned.size()) {
            const std::size_t stmt_end = cleaned.find_first_of(";{}", pos);
            const std::size_t end = (stmt_end == std::string::npos) ? cleaned.size() : stmt_end;
            const std::string_view stmt(cleaned.data() + pos, end - pos);
            pos = (stmt_end == std::string::npos) ? cleaned.size() : stmt_end + 1;

            // Parse tokens inside stmt.
            std::size_t cur = 0;
            const auto next_token = [&]() -> std::string_view {
                while (cur < stmt.size() && !is_ident_char(stmt[cur])) {
                    ++cur;
                }
                const std::size_t start = cur;
                while (cur < stmt.size() && is_ident_char(stmt[cur])) {
                    ++cur;
                }
                return stmt.substr(start, cur - start);
            };

            std::string_view tok = next_token();
            if (tok != "uniform") {
                continue;
            }

            tok = next_token();
            while (tok == "lowp" || tok == "mediump" || tok == "highp") {
                tok = next_token();
            }
            const UniformType type = parse_glsl_type(tok);
            if (type == UniformType::Unknown) {
                continue;
            }

            // Read one or more declarators separated by commas.
            while (cur < stmt.size()) {
                const std::string_view name = next_token();
                if (name.empty()) {
                    break;
                }
                add_uniform(name, type);

                // Advance to next ',' or end of statement, skipping array brackets / initializers.
                const std::size_t comma = stmt.find(',', cur);
                if (comma == std::string_view::npos) {
                    break;
                }
                cur = comma + 1;
            }
        }
    };

    scan_source(vertex_src);
    scan_source(fragment_src);

    gm_matrices_loc_ = get_uniform("gm_Matrices");
    gm_base_texture_loc_ = get_uniform("gm_BaseTexture");
    gm_alpha_test_loc_ = get_uniform("gm_AlphaTestEnabled");
    gm_alpha_ref_loc_ = get_uniform("gm_AlphaRefValue");
    gm_fog_color_loc_ = get_uniform("gm_FogColour");
}

GLint Shader::get_uniform(std::string_view name) const {
    if (program_ == 0 || name.empty()) {
        return -1;
    }
    GLint loc = uniform_location(name);
    if (loc != -1) {
        return loc;
    }
    if (name.find('[') == std::string_view::npos) {
        std::string array_name(name);
        array_name += "[0]";
        return uniform_location(array_name);
    }
    return -1;
}

int Shader::get_sampler_index(std::string_view name) const {
    const auto it = sampler_slots_.find(std::string(name));
    if (it != sampler_slots_.end()) {
        return it->second;
    }
    return -1;
}

Shader::UniformType Shader::uniform_type(GLint location) const noexcept {
    const auto it = location_to_type_.find(location);
    return it != location_to_type_.end() ? it->second : UniformType::Unknown;
}

void Shader::apply_gm_builtins(const Mat4& projection, bool alpha_test, float alpha_ref) const {
    if (program_ == 0) {
        return;
    }
    if (gm_matrices_loc_ != -1 && glUniformMatrix4fv) {
        const std::array<Mat4, 5> matrices{
            identity_mat4(),
            projection,
            identity_mat4(),
            identity_mat4(),
            projection,
        };
        glUniformMatrix4fv(gm_matrices_loc_, 5, GL_FALSE, matrices[0].m.data());
    }
    if (gm_base_texture_loc_ != -1 && glUniform1i) {
        glUniform1i(gm_base_texture_loc_, 0);
    }
    if (gm_alpha_test_loc_ != -1 && glUniform1i) {
        glUniform1i(gm_alpha_test_loc_, alpha_test ? 1 : 0);
    }
    if (gm_alpha_ref_loc_ != -1 && glUniform1f) {
        glUniform1f(gm_alpha_ref_loc_, alpha_ref);
    }
    if (gm_fog_color_loc_ != -1) {
        const auto type = uniform_type(gm_fog_color_loc_);
        if (type == UniformType::Vec4 && glUniform4f) {
            glUniform4f(gm_fog_color_loc_, 0.0f, 0.0f, 0.0f, 0.0f);
        } else if (glUniform1i) {
            glUniform1i(gm_fog_color_loc_, 0);
        }
    }
}

void Shader::set_uniform_f(GLint location, std::span<const float> values) const {
    if (program_ == 0 || location == -1 || values.empty()) {
        return;
    }

    const UniformType type = uniform_type(location);
    const std::size_t count = values.size();

    auto padded_upload = [&](std::size_t width, auto fn) {
        if (count % width == 0) {
            fn(values.data(), static_cast<GLsizei>(count / width));
            return;
        }
        const std::size_t padded_count = count + (width - (count % width));
        std::vector<float> padded(padded_count, 0.0f);
        std::copy(values.begin(), values.end(), padded.begin());
        fn(padded.data(), static_cast<GLsizei>(padded_count / width));
    };

    switch (type) {
    case UniformType::Float:
        if (count == 1 && glUniform1f) glUniform1f(location, values[0]);
        else if (glUniform1fv) glUniform1fv(location, static_cast<GLsizei>(count), values.data());
        break;
    case UniformType::Vec2:
        if (count == 2 && glUniform2f) glUniform2f(location, values[0], values[1]);
        else if (glUniform2fv) padded_upload(2, [&](const float* ptr, GLsizei n) { glUniform2fv(location, n, ptr); });
        break;
    case UniformType::Vec3:
        if (count == 3 && glUniform3f) glUniform3f(location, values[0], values[1], values[2]);
        else if (glUniform3fv) padded_upload(3, [&](const float* ptr, GLsizei n) { glUniform3fv(location, n, ptr); });
        break;
    case UniformType::Vec4:
        if (count == 4 && glUniform4f) glUniform4f(location, values[0], values[1], values[2], values[3]);
        else if (glUniform4fv) padded_upload(4, [&](const float* ptr, GLsizei n) { glUniform4fv(location, n, ptr); });
        break;
    case UniformType::Mat2:
        if (glUniformMatrix2fv) padded_upload(4, [&](const float* ptr, GLsizei n) { glUniformMatrix2fv(location, n, GL_FALSE, ptr); });
        break;
    case UniformType::Mat3:
        if (glUniformMatrix3fv) padded_upload(9, [&](const float* ptr, GLsizei n) { glUniformMatrix3fv(location, n, GL_FALSE, ptr); });
        break;
    case UniformType::Mat4:
        if (glUniformMatrix4fv) padded_upload(16, [&](const float* ptr, GLsizei n) { glUniformMatrix4fv(location, n, GL_FALSE, ptr); });
        break;
    case UniformType::Int:
    case UniformType::Bool:
        if (count == 1 && glUniform1i) glUniform1i(location, static_cast<GLint>(values[0]));
        break;
    case UniformType::IVec2:
        if (count >= 2 && glUniform2i) glUniform2i(location, static_cast<GLint>(values[0]), static_cast<GLint>(values[1]));
        break;
    case UniformType::IVec3:
        if (count >= 3 && glUniform3i) glUniform3i(location, static_cast<GLint>(values[0]), static_cast<GLint>(values[1]), static_cast<GLint>(values[2]));
        break;
    case UniformType::IVec4:
        if (count >= 4 && glUniform4i) glUniform4i(location, static_cast<GLint>(values[0]), static_cast<GLint>(values[1]), static_cast<GLint>(values[2]), static_cast<GLint>(values[3]));
        break;
    default:
        if (count == 1 && glUniform1f) glUniform1f(location, values[0]);
        else if (count == 2 && glUniform2f) glUniform2f(location, values[0], values[1]);
        else if (count == 3 && glUniform3f) glUniform3f(location, values[0], values[1], values[2]);
        else if (count == 4 && glUniform4f) glUniform4f(location, values[0], values[1], values[2], values[3]);
        else if (glUniform1fv) glUniform1fv(location, static_cast<GLsizei>(count), values.data());
        break;
    }
}

void Shader::set_uniform_f(GLint location, std::span<const double> values) const {
    if (values.empty()) {
        return;
    }
    if (values.size() <= 16) {
        std::array<float, 16> buf{};
        for (std::size_t i = 0; i < values.size(); ++i) {
            buf[i] = static_cast<float>(values[i]);
        }
        set_uniform_f(location, std::span<const float>(buf.data(), values.size()));
        return;
    }
    std::vector<float> buf(values.size());
    for (std::size_t i = 0; i < values.size(); ++i) {
        buf[i] = static_cast<float>(values[i]);
    }
    set_uniform_f(location, std::span<const float>(buf));
}

void Shader::set_uniform_i(GLint location, std::span<const int> values) const {
    if (program_ == 0 || location == -1 || values.empty()) {
        return;
    }

    const UniformType type = uniform_type(location);
    const std::size_t count = values.size();

    switch (type) {
    case UniformType::Int:
    case UniformType::Bool:
    case UniformType::Sampler2D:
        if (count == 1 && glUniform1i) glUniform1i(location, values[0]);
        else if (glUniform1iv) glUniform1iv(location, static_cast<GLsizei>(count), values.data());
        break;
    case UniformType::IVec2:
        if (count == 2 && glUniform2i) glUniform2i(location, values[0], values[1]);
        else if (glUniform2iv) glUniform2iv(location, static_cast<GLsizei>(count / 2), values.data());
        break;
    case UniformType::IVec3:
        if (count == 3 && glUniform3i) glUniform3i(location, values[0], values[1], values[2]);
        else if (glUniform3iv) glUniform3iv(location, static_cast<GLsizei>(count / 3), values.data());
        break;
    case UniformType::IVec4:
        if (count == 4 && glUniform4i) glUniform4i(location, values[0], values[1], values[2], values[3]);
        else if (glUniform4iv) glUniform4iv(location, static_cast<GLsizei>(count / 4), values.data());
        break;
    default:
        if (count == 1 && glUniform1i) glUniform1i(location, values[0]);
        else if (count == 2 && glUniform2i) glUniform2i(location, values[0], values[1]);
        else if (count == 3 && glUniform3i) glUniform3i(location, values[0], values[1], values[2]);
        else if (count == 4 && glUniform4i) glUniform4i(location, values[0], values[1], values[2], values[3]);
        else if (glUniform1iv) glUniform1iv(location, static_cast<GLsizei>(count), values.data());
        break;
    }
}

void Shader::set_uniform_i(GLint location, std::span<const double> values) const {
    if (values.empty()) {
        return;
    }
    if (values.size() <= 16) {
        std::array<int, 16> buf{};
        for (std::size_t i = 0; i < values.size(); ++i) {
            buf[i] = static_cast<int>(values[i]);
        }
        set_uniform_i(location, std::span<const int>(buf.data(), values.size()));
        return;
    }
    std::vector<int> buf(values.size());
    for (std::size_t i = 0; i < values.size(); ++i) {
        buf[i] = static_cast<int>(values[i]);
    }
    set_uniform_i(location, std::span<const int>(buf));
}

void Shader::bind_texture_stage(int sampler_slot, GLuint texture_id) {
    if (sampler_slot < 0 || !glActiveTexture || !glBindTexture) {
        return;
    }
    glActiveTexture(static_cast<GLenum>(GL_TEXTURE0 + sampler_slot));
    glBindTexture(GL_TEXTURE_2D, texture_id);
    if (sampler_slot != 0) {
        glActiveTexture(GL_TEXTURE0);
    }
}

bool GmlShaderCache::compile(int shader_id, const GmlShaderSource& source) {
    if (shader_id < 0) {
        return false;
    }
    auto& entry = entries_[shader_id];
    if (entry.attempted) {
        return entry.compiled;
    }
    entry.attempted = true;
    entry.compiled = false;
    entry.error_log.clear();

    auto try_pair = [&](std::string_view vert, std::string_view frag) -> bool {
        if (vert.empty() || frag.empty()) {
            return false;
        }
        auto sh = std::make_unique<Shader>();
        if (sh->init_gml(vert, frag)) {
            entry.shader = std::move(sh);
            entry.compiled = true;
            entry.error_log.clear();
            return true;
        }
        entry.error_log = sh->error_log();
        return false;
    };

    if (try_pair(source.glsl_vertex, source.glsl_fragment)) {
        return true;
    }
    if (try_pair(source.glsl_es_vertex, source.glsl_es_fragment)) {
        return true;
    }

    if (entry.error_log.empty()) {
        entry.error_log = "No GLSL or GLSL ES shader source available";
    }
    return false;
}

Shader* GmlShaderCache::get(int shader_id) const noexcept {
    const auto it = entries_.find(shader_id);
    if (it == entries_.end() || !it->second.compiled || !it->second.shader || !it->second.shader->is_valid()) {
        return nullptr;
    }
    return it->second.shader.get();
}

bool GmlShaderCache::is_compiled(int shader_id) const noexcept {
    return get(shader_id) != nullptr;
}

GLint GmlShaderCache::get_uniform(int shader_id, std::string_view name) const {
    Shader* sh = get(shader_id);
    return sh ? sh->get_uniform(name) : -1;
}

int GmlShaderCache::get_sampler_index(int shader_id, std::string_view name) const {
    Shader* sh = get(shader_id);
    return sh ? sh->get_sampler_index(name) : -1;
}

std::string_view GmlShaderCache::error_log(int shader_id) const noexcept {
    const auto it = entries_.find(shader_id);
    return it != entries_.end() ? std::string_view(it->second.error_log) : std::string_view{};
}

void GmlShaderCache::clear() noexcept {
    entries_.clear();
}

} // namespace regml::glmodern
