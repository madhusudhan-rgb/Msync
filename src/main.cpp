#include <iostream>
#include <cstring>
#include <vector>
#include <string>
#include <filesystem>
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <cstdint>
#include <cstdlib>
#include <cctype>

#include <GLFW/glfw3.h>
#include <GL/gl.h>

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"
#include "mp3imgui.h"

#define STB_IMAGE_IMPLEMENTATION
#include <stb/stb_image.h>

namespace fs = std::filesystem;

// ---- State ----
static std::vector<std::string> playlist;
static int current_index = -1, selected = -1;
static bool repeat_all = false, repeat_one = false, shuffle = false;
static char path_buf[2048] = "", folder_buf[2048] = "";
static std::string status_msg;
static GLuint cover_tex = 0;
static int cover_w = 0, cover_h = 0;

static const std::vector<std::string> audio_exts = {
    ".mp3", ".wav", ".ogg", ".flac", ".m4a", ".aac", ".wma", ".mp4"
};

// ---- Cover art ----
static GLuint load_texture(const unsigned char* data, int size)
{
    unsigned char* pixels = stbi_load_from_memory(
        data, size, &cover_w, &cover_h, nullptr, 4
    );
    if (!pixels) return 0;

    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, cover_w, cover_h,
                 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);

    stbi_image_free(pixels);
    return tex;
}

static GLuint load_cover(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    unsigned char hdr[10];

    if (!f.read((char*)hdr, 10) ||
        std::memcmp(hdr, "ID3", 3) != 0)
        return 0;

    uint32_t size = ((hdr[6] & 127) << 21) |
                    ((hdr[7] & 127) << 14) |
                    ((hdr[8] & 127) << 7) | (hdr[9] & 127);

    std::vector<unsigned char> tag(size);
    if (!f.read((char*)tag.data(), size)) return 0;

    for (size_t i = 0; i + 10 <= tag.size();)
    {
        if (!tag[i]) break;

        std::string id((char*)&tag[i], 4);
        const auto* b = &tag[i + 4];

        uint32_t n = hdr[3] == 4
            ? ((b[0] & 127) << 21) | ((b[1] & 127) << 14) |
              ((b[2] & 127) << 7) | (b[3] & 127)
            : (uint32_t(b[0]) << 24) | (b[1] << 16) |
              (b[2] << 8) | b[3];

        i += 10;
        if (!n || n > tag.size() - i) break;

        if (id == "APIC" && n > 3)
        {
            const auto* p = &tag[i];
            const auto* end = p + n;
            unsigned char enc = *p++;

            while (p < end && *p) ++p;
            if (end - p < 2) return 0;
            p += 2; // MIME terminator and picture type

            if (enc == 1 || enc == 2) {
                while (p + 1 < end && (p[0] || p[1])) p += 2;
                if (end - p < 2) return 0;
                p += 2;
            } else {
                while (p < end && *p) ++p;
                if (p < end) ++p;
            }

            if (p < end) return load_texture(p, (int)(end - p));
        }
        i += n;
    }
    return 0;
}

static void clear_cover()
{
    if (cover_tex) glDeleteTextures(1, &cover_tex);
    cover_tex = 0;
}

// ---- File management ----
static std::string run_zenity(const char* args)
{
    std::string cmd = std::string("zenity ") + args + " 2>/dev/null";
    FILE* f = popen(cmd.c_str(), "r");
    if (!f) return "";

    char buf[4096];
    std::string out;
    while (fgets(buf, sizeof(buf), f)) out += buf;
    pclose(f);

    while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
        out.pop_back();

    return out;
}

static bool is_audio_file(const fs::path& p)
{
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
        [](unsigned char c) { return std::tolower(c); });

    return std::find(audio_exts.begin(), audio_exts.end(), ext)
           != audio_exts.end();
}

// ---- Playback ----
static void play_index(int idx)
{
    if (idx < 0 || idx >= (int)playlist.size()) return;

    current_index = idx;
    mp3::load(playlist[idx]);
    mp3::play();

    clear_cover();
    cover_tex = load_cover(playlist[idx]);
}

static void next_track()
{
    int n = (int)playlist.size();
    if (!n) return;

    if (repeat_one && current_index >= 0) {
        play_index(current_index);
        return;
    }

    int next = current_index + 1;

    if (shuffle && n > 1) {
        do { next = rand() % n; } while (next == current_index);
    } else if (next >= n) {
        if (!repeat_all) {
            mp3::stop();
            return;
        }
        next = 0;
    }

    play_index(next);
}

static void prev_track()
{
    if (playlist.empty()) return;

    int prev = current_index - 1;
    if (prev < 0)
        prev = repeat_all ? (int)playlist.size() - 1 : 0;

    play_index(prev);
}

static void add_path(const fs::path& p)
{
    std::error_code ec;
    int added = 0;

    if (fs::is_directory(p, ec)) {
        fs::recursive_directory_iterator it(
            p, fs::directory_options::skip_permission_denied, ec
        ), end;

        for (; it != end; it.increment(ec)) {
            if (ec) break;
            if (it->is_regular_file(ec) && is_audio_file(it->path())) {
                playlist.push_back(it->path().string());
                ++added;
            }
        }
    } else if (fs::is_regular_file(p, ec) && is_audio_file(p)) {
        playlist.push_back(p.string());
        ++added;
    }

    status_msg = "Added " + std::to_string(added) + " track(s).";
    if (current_index < 0 && !playlist.empty()) play_index(0);
}

static void drop_callback(GLFWwindow*, int count, const char** paths)
{
    for (int i = 0; i < count; ++i)
        if (paths[i]) add_path(paths[i]);
}

// ---- Navbar ----
static void render_navbar()
{
    float spacing = ImGui::GetStyle().ItemSpacing.x;
    float width = (ImGui::GetContentRegionAvail().x - spacing * 4) / 5;
    ImVec2 size(width, 36);

    auto toggle = [&](const char* label, bool& state)
    {
        bool active = state;
        if (active)
            ImGui::PushStyleColor(ImGuiCol_Button,
                                  ImVec4(0.2f, 0.55f, 0.35f, 1));
        if (ImGui::Button(label, size)) state = !state;
        if (active) ImGui::PopStyleColor();
    };

    toggle("Shuffle", shuffle);
    ImGui::SameLine();

    if (ImGui::Button("<<", size)) prev_track();
    ImGui::SameLine();

    ImGui::PushStyleColor(ImGuiCol_Button,
                          ImVec4(0.2f, 0.45f, 0.75f, 1));

    if (mp3::is_playing()) {
        if (ImGui::Button("Pause", size)) mp3::pause();
    } else {
        if (ImGui::Button("Play", size)) {
            if (mp3::is_loaded()) mp3::play();
            else if (!playlist.empty())
                play_index(current_index >= 0 ? current_index : 0);
        }
    }

    ImGui::PopStyleColor();
    ImGui::SameLine();

    if (ImGui::Button(">>", size)) next_track();
    ImGui::SameLine();

    toggle("Repeat", repeat_all);
}

// ---- UI ----
static void render_ui()
{
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);

    ImGui::Begin("Msync", nullptr,
        ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoTitleBar);

    ImGui::TextDisabled("V1.1.0");
    ImGui::Separator();

    // File selection
    static int mode = 1;
    const char* modes[] = {"Input path", "Files"};
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.55f);
    ImGui::Combo("Files", &mode, modes, 2);

    if (mode == 0)
    {
        ImGui::InputText("File", path_buf, sizeof(path_buf));
        ImGui::SameLine();
        if (ImGui::Button("Add File")) {
            add_path(path_buf);
            path_buf[0] = '\0';
        }

        ImGui::InputText("Folder", folder_buf, sizeof(folder_buf));
        ImGui::SameLine();
        if (ImGui::Button("Add Folder")) {
            add_path(folder_buf);
            folder_buf[0] = '\0';
        }
    }
    else
    {
        if (ImGui::Button("Select File")) {
            auto p = run_zenity("--file-selection --title=\"Select audio file\"");
            if (!p.empty()) add_path(p);
        }

        ImGui::SameLine();

        if (ImGui::Button("Browse Folder")) {
            auto p = run_zenity("--file-selection --directory --title=\"Select music folder\"");
            if (!p.empty()) add_path(p);
        }
    }

    if (!status_msg.empty())
        ImGui::TextColored(ImVec4(0.8f, 0.9f, 0.3f, 1),
                           "%s", status_msg.c_str());

    // Navigation bar
    ImGui::Spacing();
    ImGui::Separator();
    render_navbar();
    ImGui::Separator();

    // Now playing plus the art cover display
    // has the hardcoded sizes
    if (mp3::is_loading()) {
        ImGui::Text("Loading...");
    } else if (mp3::is_loaded()) {
        if (cover_tex) {
           
            ImGui::Image((ImTextureID)(intptr_t)cover_tex,
                         ImVec2(250, 350));
            ImGui::SameLine();
        }
        
        ImGui::BeginGroup();
        ImGui::Separator();
        ImGui::Text("Now Playing: %s", mp3::title().c_str());

        float pos = (float)mp3::position();
        float dur = std::max(1.0f, (float)mp3::duration());

        if (ImGui::SliderFloat("##seek", &pos, 0, dur, "%.1f s"))
            mp3::seek(pos);

        ImGui::Text("%.1f / %.1f s", pos, dur);

        float vol = mp3::volume();
        if (ImGui::SliderFloat("Volume", &vol, 0, 1))
            mp3::set_volume(vol);

        ImGui::Checkbox("Repeat Once", &repeat_one);
        ImGui::EndGroup();
    } else {
        ImGui::TextDisabled("No track loaded.");
    }

    // Playlist
    ImGui::Separator();

    if (ImGui::Button("Remove Selected") &&
        selected >= 0 && selected < (int)playlist.size())
    {
        playlist.erase(playlist.begin() + selected);

        if (playlist.empty()) {
            current_index = -1;
            mp3::stop();
            clear_cover();
        } else if (selected < current_index) {
            --current_index;
        } else if (selected == current_index) {
            play_index(current_index < (int)playlist.size()
                       ? current_index : 0);
        }

        selected = -1;
    }

    ImGui::SameLine();

    if (ImGui::Button("Clear")) {
        playlist.clear();
        current_index = selected = -1;
        mp3::stop();
        clear_cover();
    }

    float height = std::max(120.0f, ImGui::GetIO().DisplaySize.y * 0.32f);
    ImGui::BeginChild("Playlist", ImVec2(0, height), true);

    for (int i = 0; i < (int)playlist.size(); ++i)
    {
        std::string name = fs::path(playlist[i]).filename().string();

        if (i == current_index)
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.3f, 1, 0.3f, 1));

        if (ImGui::Selectable(name.c_str(), selected == i))
            selected = i;

        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0))
            play_index(i);

        if (i == current_index) ImGui::PopStyleColor();
    }

    ImGui::EndChild();
    ImGui::End();

    if (mp3::finished()) {
        mp3::clear_finished();
        next_track();
    }
}

// ---- Main process
int main(int argc, char** argv)
{
    glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11);
    if (!glfwInit()) return 1;

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);

    GLFWwindow* window = glfwCreateWindow(1000, 1100, "Msync", nullptr, nullptr);
    if (!window) {
        glfwTerminate();
        return 1;
    }

    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);
    //glfwMaximizeWindow(window);
    glfwSetDropCallback(window, drop_callback);

    if (!mp3::init()) std::cerr << "Audio init failed\n";
    if (argc > 1) add_path(argv[1]);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();

    float x = 1, y = 1;
    glfwGetWindowContentScale(window, &x, &y);
    float scale = std::max(1.0f, (x + y) * 0.5f);
    ImGui::GetStyle().ScaleAllSizes(scale);
    ImGui::GetIO().FontGlobalScale = scale;

    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 330");

    while (!glfwWindowShouldClose(window))
    {
        glfwPollEvents();
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        render_ui();

        ImGui::Render();
        int w, h;
        glfwGetFramebufferSize(window, &w, &h);
        glViewport(0, 0, w, h);
        glClearColor(0.08f, 0.08f, 0.09f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(window);
    }

    clear_cover();
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    mp3::shutdown();
    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}