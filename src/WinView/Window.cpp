#include "../../include/Window/Window.h"
#include "../../include/ThirdParty/stb_image.h"
#include "../../include/Textures/StbFlipScope.h"

#include <cstdio>
#include <cstdlib>
#include <iostream>

int width, height, channels;

namespace
{
    constexpr int kAnyProfile = 0;
    constexpr int kDefaultWindowWidth = 1000;
    constexpr int kDefaultWindowHeight = 800;

    // ModuHub hands the editor its own window rectangle ("x,y,w,h[,maximized]") so the editor
    // opens exactly where the Hub is, underneath it, and simply takes its place once the Hub
    // closes. Positions are ignored where the compositor owns placement (Wayland).
    struct HandoffGeometry
    {
        bool valid = false;
        int x = 0, y = 0, w = 0, h = 0;
        bool maximized = false;
    };

    const HandoffGeometry& handoffGeometry()
    {
        static const HandoffGeometry geometry = []() {
            HandoffGeometry g;
            const char* env = std::getenv("MODUHUB_WINDOW_GEOMETRY");
            if (!env || !*env) return g;
            int mx = 0;
            if (std::sscanf(env, "%d,%d,%d,%d,%d", &g.x, &g.y, &g.w, &g.h, &mx) >= 4 && g.w >= 200 && g.h >= 150)
            {
                g.valid = true;
                g.maximized = mx != 0;
            }
            return g;
        }();
        return geometry;
    }

    void applyHandoffHints()
    {
        const HandoffGeometry& g = handoffGeometry();
        if (!g.valid) return;
        // Stay behind the Hub while booting instead of grabbing focus.
        glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_FALSE);
        glfwWindowHint(GLFW_FOCUSED, GLFW_FALSE);
        if (g.maximized) glfwWindowHint(GLFW_MAXIMIZED, GLFW_TRUE);
    }

    void glfwErrorCallback(int code, const char* description)
    {
        std::cerr << "GLFW error (" << code << "): "
                  << (description ? description : "unknown")
                  << "\n";
    }

    void centerWindowOnPrimaryMonitor(GLFWwindow* window)
    {
        if (!window) return;
        if (const HandoffGeometry& g = handoffGeometry(); g.valid)
        {
#if defined(__linux__) && !defined(__ANDROID__)
            if (glfwGetPlatform() == GLFW_PLATFORM_WAYLAND) return;
#endif
            if (!g.maximized) glfwSetWindowPos(window, g.x, g.y);
            return;
        }
#if defined(__linux__) && !defined(__ANDROID__)
        // Wayland does not allow clients to set absolute window positions.
        if (glfwGetPlatform() == GLFW_PLATFORM_WAYLAND) {
            return;
        }
#endif

        GLFWmonitor* monitor = glfwGetPrimaryMonitor();
        if (!monitor) return;

        int workX = 0;
        int workY = 0;
        int workW = 0;
        int workH = 0;
        glfwGetMonitorWorkarea(monitor, &workX, &workY, &workW, &workH);
        if (workW <= 0 || workH <= 0) {
            const GLFWvidmode* mode = glfwGetVideoMode(monitor);
            if (!mode) return;
            workW = mode->width;
            workH = mode->height;
            workX = 0;
            workY = 0;
        }

        int windowW = 0;
        int windowH = 0;
        glfwGetWindowSize(window, &windowW, &windowH);
        if (windowW <= 0) windowW = kDefaultWindowWidth;
        if (windowH <= 0) windowH = kDefaultWindowHeight;

        const int centeredX = workX + (workW - windowW) / 2;
        const int centeredY = workY + (workH - windowH) / 2;
        glfwSetWindowPos(window, centeredX, centeredY);
    }

    GLFWwindow* tryCreateWindow(int major, int minor, int profile)
    {
        glfwDefaultWindowHints();
#if MODULARITY_OPENGL_ES
        glfwWindowHint(GLFW_CLIENT_API, GLFW_OPENGL_ES_API);
#else
        glfwWindowHint(GLFW_CLIENT_API, GLFW_OPENGL_API);
#endif
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, major);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, minor);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        applyHandoffHints();

        if (!MODULARITY_OPENGL_ES && profile != kAnyProfile)
        {
            glfwWindowHint(GLFW_OPENGL_PROFILE, profile);
#if defined(__APPLE__)
            glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GLFW_TRUE);
#endif
        }

        const HandoffGeometry& g = handoffGeometry();
        return glfwCreateWindow(g.valid ? g.w : kDefaultWindowWidth, g.valid ? g.h : kDefaultWindowHeight,
                                "Modularity", nullptr, nullptr);
    }

    GLFWwindow* tryCreateVulkanWindow()
    {
        glfwDefaultWindowHints();
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        applyHandoffHints();

        const HandoffGeometry& g = handoffGeometry();
        return glfwCreateWindow(g.valid ? g.w : kDefaultWindowWidth, g.valid ? g.h : kDefaultWindowHeight,
                                "Modularity", nullptr, nullptr);
    }

    bool loadOpenGLFunctions()
    {
#if MODULARITY_OPENGL_ES
        return true;
#else
        return gladLoadGLLoader((GLADloadproc)glfwGetProcAddress) != 0;
#endif
    }

} // namespace

GLFWwindow* Window::makeWindow(Modularity::GraphicsBackend backend)
{
#if defined(__ANDROID__)
    glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_NULL);
#elif defined(__APPLE__)
    glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_COCOA);
    glfwInitHint(GLFW_COCOA_CHDIR_RESOURCES, GLFW_FALSE);
#elif defined(__linux__)
    const char* wayland_display = std::getenv("WAYLAND_DISPLAY");
    const char* x11_display     = std::getenv("DISPLAY");

    if (wayland_display && *wayland_display &&
        glfwPlatformSupported(GLFW_PLATFORM_WAYLAND))
    {
        glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_WAYLAND);
    }
    else if (x11_display && *x11_display &&
             glfwPlatformSupported(GLFW_PLATFORM_X11))
    {
        glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11);
    }
    else
    {
        glfwInitHint(GLFW_PLATFORM, GLFW_ANY_PLATFORM);
    }
#endif

    glfwSetErrorCallback(glfwErrorCallback);

    if (!glfwInit())
    {
        std::cerr << "Failed to initialize GLFW\n";
        return nullptr;
    }

    initialized = true;
    GLFWwindow* window = nullptr;

    if (backend == Modularity::GraphicsBackend::Vulkan)
    {
        window = tryCreateVulkanWindow();

        if (!window)
        {
            std::cerr << "Failed to create GLFW window (Vulkan no-API)\n";
        }
    }
    else
    {
#ifdef __ANDROID__
        window = tryCreateVulkanWindow();
        if (!window)
        {
            std::cerr << "Failed to create null-backend GLFW window\n";
        }
#elif MODULARITY_OPENGL_ES
        window = tryCreateWindow(3, 0, kAnyProfile);

        if (!window)
        {
            std::cerr << "Failed to create GLFW window (OpenGL ES 3.0). Retrying...\n";
            window = tryCreateWindow(2, 0, kAnyProfile);
        }
#else
#if defined(__APPLE__)
        window = tryCreateWindow(4, 1, GLFW_OPENGL_CORE_PROFILE);
        if (!window)
        {
            window = tryCreateWindow(3, 3, GLFW_OPENGL_CORE_PROFILE);
        }
#else
        {
            static const int kCoreLadder[][2] = { {4, 6}, {4, 5}, {4, 3}, {3, 3} };
            for (const auto& version : kCoreLadder)
            {
                window = tryCreateWindow(version[0], version[1], GLFW_OPENGL_CORE_PROFILE);
                if (window) break;
            }
        }

        if (!window)
        {
            std::cerr << "Failed to create GLFW window (OpenGL 3.3 core). Retrying...\n";
            window = tryCreateWindow(3, 3, kAnyProfile);
        }

        if (!window)
        {
            std::cerr << "Failed to create GLFW window (OpenGL 3.3 any). Retrying...\n";
            window = tryCreateWindow(3, 0, kAnyProfile);
        }

        if (!window)
        {
            std::cerr << "Failed to create GLFW window (OpenGL 3.0 any). Retrying...\n";
            window = tryCreateWindow(2, 1, kAnyProfile);
        }
#endif
#endif
    }

    if (!window)
    {
        std::cerr << "Failed to create GLFW window\n";
        return nullptr;
    }

#ifndef __ANDROID__
    if (backend == Modularity::GraphicsBackend::OpenGL)
    {
        glfwMakeContextCurrent(window);
        glfwSwapInterval(0);

        if (!loadOpenGLFunctions())
        {
            std::cerr << "Failed to initialize " << Modularity::OpenGLApiName() << " functions\n";
            return nullptr;
        }

        // The version string alone does not say which GPU ran - on a hybrid laptop that is the
        // first thing a performance report needs.
        std::cout << Modularity::OpenGLApiName() << ": " << glGetString(GL_VERSION)
                  << " | " << glGetString(GL_RENDERER) << " (" << glGetString(GL_VENDOR) << ")\n";
    }
#endif

#if !defined(__APPLE__)
    // GLFW window icons are top-row-first.
    const StbFlipScope flipForIcon(false);
    unsigned char* pixels = stbi_load(
        "Resources/Engine-Root/Modu-Logo.png",
        &width,
        &height,
        &channels,
        4
    );
    if (pixels)
    {
        GLFWimage icon;
        icon.width  = width;
        icon.height = height;
        icon.pixels = pixels;

        glfwSetWindowIcon(window, 1, &icon);
        stbi_image_free(pixels);
    }
#endif

    centerWindowOnPrimaryMonitor(window);
    glfwShowWindow(window);

    return window;
}
