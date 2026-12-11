/*
  ==============================================================================

   This file is part of the JUCE framework.
   Copyright (c) Raw Material Software Limited

   JUCE is an open source framework subject to commercial or open source
   licensing.

   By downloading, installing, or using the JUCE framework, or combining the
   JUCE framework with any other source code, object code, content or any other
   copyrightable work, you agree to the terms of the JUCE End User Licence
   Agreement, and all incorporated terms including the JUCE Privacy Policy and
   the JUCE Website Terms of Service, as applicable, which will bind you. If you
   do not agree to the terms of these agreements, we will not license the JUCE
   framework to you, and you must discontinue the installation or download
   process and cease use of the JUCE framework.

   JUCE End User Licence Agreement: https://juce.com/legal/juce-9-licence/
   JUCE Privacy Policy: https://juce.com/juce-privacy-policy
   JUCE Website Terms of Service: https://juce.com/juce-website-terms-of-service/

   Or:

   You may also use this code under the terms of the AGPLv3:
   https://www.gnu.org/licenses/agpl-3.0.en.html

   THE JUCE FRAMEWORK IS PROVIDED "AS IS" WITHOUT ANY WARRANTY, AND ALL
   WARRANTIES, WHETHER EXPRESSED OR IMPLIED, INCLUDING WARRANTY OF
   MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE, ARE DISCLAIMED.

  ==============================================================================
*/

namespace juce
{

struct XFreeDeleter
{
    void operator() (void* ptr) const
    {
        if (ptr != nullptr)
            X11Symbols::getInstance()->xFree (ptr);
    }
};

template <typename Data>
std::unique_ptr<Data, XFreeDeleter> makeXFreePtr (Data* raw) { return std::unique_ptr<Data, XFreeDeleter> (raw); }

//==============================================================================
// Defined in juce_Windowing_linux.cpp
void juce_LinuxAddRepaintListener (ComponentPeer*, Component* dummy);
void juce_LinuxRemoveRepaintListener (ComponentPeer*, Component* dummy);

bool OpenGLHelpers::isOpenGLES()
{
    if (getLinuxGLBackend() == LinuxGLBackend::glx)
        return false;

    return eglQueryAPI() == EGL_OPENGL_ES_API;
}

class PeerListener : private ComponentMovementWatcher
{
public:
    PeerListener (Component& comp, Window embeddedWindow)
        : ComponentMovementWatcher (&comp),
          window (embeddedWindow),
          association (comp.getPeer(), window) {}

private:
    using ComponentMovementWatcher::componentMovedOrResized,
          ComponentMovementWatcher::componentVisibilityChanged;

    void componentMovedOrResized (bool, bool) override {}
    void componentVisibilityChanged() override {}

    void componentPeerChanged() override
    {
        // This should not be rewritten as a ternary expression or similar.
        // The old association must be destroyed before the new one is created.
        association = {};

        if (auto* comp = getComponent())
            association = ScopedWindowAssociation (comp->getPeer(), window);
    }

    Window window{};
    ScopedWindowAssociation association;
};

JUCE_BEGIN_IGNORE_WARNINGS_GCC_LIKE ("-Wzero-as-null-pointer-constant")
static constexpr EGLContext nullContext = EGL_NO_CONTEXT;
static constexpr EGLDisplay nullDisplay = EGL_NO_DISPLAY;
static constexpr EGLSurface nullSurface = EGL_NO_SURFACE;
JUCE_END_IGNORE_WARNINGS_GCC_LIKE

//==============================================================================
/*  The part of a native context that depends on the API creating it (see getLinuxGLBackend()):
    the framebuffer config, the context and the surface it draws to. The NativeContext owns the
    X window both of them draw into.
*/
struct LinuxGLSurfaceContext
{
    virtual ~LinuxGLSurfaceContext() = default;

    /*  Chooses a framebuffer config for the pixel format, on the message thread.
        Returns the visual of the config, or nullopt when the API can't serve this display.
    */
    virtual std::optional<std::tuple<Visual*, int>> chooseConfig (const OpenGLPixelFormat&, bool useMultisampling) = 0;

    // Called on the render thread
    virtual bool createContext (Window, void* contextToShareWith) = 0;
    virtual void destroyContext() = 0;
    virtual bool makeActive() const = 0;
    virtual bool isActive() const = 0;
    virtual void swapBuffers() = 0;
    virtual void setSwapInterval (int numFramesPerSwap) = 0;
    virtual void* getRawContext() const = 0;
};

//==============================================================================
class EGLSurfaceContext final : public LinuxGLSurfaceContext
{
public:
    EGLSurfaceContext (::Display* displayIn, OpenGLAPI apiIn, OpenGLVersion versionIn, OpenGLProfile profileIn)
        : display (displayIn), api (apiIn), version (versionIn), profile (profileIn) {}

    ~EGLSurfaceContext() override
    {
        eglSurface.reset();
        renderContext.reset();

        if (eglDisplay != nullDisplay)
            eglTerminate (eglDisplay);
    }

    std::optional<std::tuple<Visual*, int>> chooseConfig (const OpenGLPixelFormat& format, bool useMultisampling) override
    {
        const auto* ext = eglQueryString (nullDisplay, EGL_EXTENSIONS);

        if (ext == nullptr)
        {
            // JUCE needs the EGL implementation to support at least the X11
            // platform extension.
            jassertfalse;
            return {};
        }

        const auto platformDisplayToken = std::invoke ([&]() -> std::optional<EGLenum>
        {
            if (strstr (ext, "EGL_KHR_platform_x11") != nullptr)
                return EGL_PLATFORM_X11_KHR;

            if (strstr (ext, "EGL_EXT_platform_x11") != nullptr)
                return EGL_PLATFORM_X11_EXT;

            return {};
        });

        if (! platformDisplayToken.has_value())
        {
            // At the moment JUCE can only create a GL context under X11.
            // If this EGL implementation doesn't support X11, things would break
            // when we tried to pass an X11 display/window/etc. into EGL functions.
            jassertfalse;
            return {};
        }

        eglDisplay = eglGetPlatformDisplay (*platformDisplayToken, display, nullptr);

        if (eglDisplay == nullDisplay)
            return {};

        {
            EGLint major = 0, minor = 0;

            if (! eglInitialize (eglDisplay, &major, &minor))
                return {};
        }

        const EGLint optionalAttribs[]
        {
            EGL_SAMPLE_BUFFERS, useMultisampling ? 1 : 0,
            EGL_SAMPLES,        format.multisamplingLevel
        };

        if (! tryChooseConfig (format, optionalAttribs) && ! tryChooseConfig (format, {}))
            return {};

        EGLint nativeVisualId = 0;
        eglGetConfigAttrib (eglDisplay, eglConfig, EGL_NATIVE_VISUAL_ID, &nativeVisualId);

        XVisualInfo visualInfo{};
        visualInfo.visualid = (VisualID) nativeVisualId;
        int numVisuals = 0;
        auto xVisualInfo = makeXFreePtr (X11Symbols::getInstance()->xGetVisualInfo (display,
                                                                                    VisualIDMask,
                                                                                    &visualInfo,
                                                                                    &numVisuals));

        if (xVisualInfo != nullptr && numVisuals > 0)
            return std::tuple { xVisualInfo->visual, xVisualInfo->depth };

        return std::tuple { DefaultVisual (display, DefaultScreen (display)),
                            DefaultDepth  (display, DefaultScreen (display)) };
    }

    bool createContext (Window window, void* contextToShareWith) override
    {
        renderContext = EGLHelpers::initEGLContext (api, version, profile, eglDisplay, eglConfig, contextToShareWith);

        if (renderContext == nullptr)
            return false;

        embeddedWindow = window;
        eglSurface = PtrEGLSurface { eglCreatePlatformWindowSurface (eglDisplay,
                                                                     eglConfig,
                                                                     &embeddedWindow,
                                                                     nullptr),
                                     eglDisplay };

        return eglSurface != nullptr;
    }

    void destroyContext() override
    {
        renderContext.reset();
        eglSurface.reset();
    }

    bool makeActive() const override
    {
        return renderContext != nullptr
                 && eglSurface != nullptr
                 && eglMakeCurrent (eglDisplay, eglSurface.get(), eglSurface.get(), renderContext.get());
    }

    bool isActive() const override
    {
        return eglGetCurrentContext() == renderContext.get() && renderContext != nullptr;
    }

    static void deactivateCurrentContext()
    {
        const auto currentDisplay = eglGetCurrentDisplay();

        if (currentDisplay != nullDisplay)
            eglMakeCurrent (currentDisplay, nullSurface, nullSurface, nullContext);
    }

    void swapBuffers() override
    {
        eglSwapBuffers (eglDisplay, eglSurface.get());
    }

    void setSwapInterval (int numFramesPerSwap) override
    {
        eglSwapInterval (eglDisplay, numFramesPerSwap);
    }

    void* getRawContext() const override        { return renderContext.get(); }

private:
    using PtrEGLContext = EGLHelpers::PtrEGLContext;
    using PtrEGLSurface = EGLHelpers::PtrEGLSurface;

    bool tryChooseConfig (const OpenGLPixelFormat& format, Span<const EGLint> optionalAttribs)
    {
        std::vector<EGLint> allAttribs
        {
            EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
            EGL_RENDERABLE_TYPE, api == OpenGLAPI::openGLES ? EGL_OPENGL_ES2_BIT : EGL_OPENGL_BIT,
            EGL_RED_SIZE,        format.redBits,
            EGL_GREEN_SIZE,      format.greenBits,
            EGL_BLUE_SIZE,       format.blueBits,
            EGL_ALPHA_SIZE,      format.alphaBits,
            EGL_DEPTH_SIZE,      format.depthBufferBits,
            EGL_STENCIL_SIZE,    format.stencilBufferBits,
        };

        allAttribs.insert (allAttribs.end(), optionalAttribs.begin(), optionalAttribs.end());

        allAttribs.push_back (EGL_NONE);

        EGLint numConfigs = 0;
        return eglChooseConfig (eglDisplay, allAttribs.data(), &eglConfig, 1, &numConfigs) && numConfigs > 0;
    }

    ::Display* display = nullptr;
    EGLDisplay eglDisplay = nullDisplay;
    EGLConfig eglConfig = nullptr;
    PtrEGLContext renderContext;
    PtrEGLSurface eglSurface;
    Window embeddedWindow = {};

    OpenGLAPI api{};
    OpenGLVersion version{};
    OpenGLProfile profile{};
};

//==============================================================================
#if ! JUCE_OPENGL_ES

class GLXSurfaceContext final : public LinuxGLSurfaceContext
{
public:
    GLXSurfaceContext (::Display* displayIn, OpenGLVersion versionIn, OpenGLProfile profileIn)
        : display (displayIn), version (versionIn), profile (profileIn) {}

    ~GLXSurfaceContext() override
    {
        destroyContext();
    }

    std::optional<std::tuple<Visual*, int>> chooseConfig (const OpenGLPixelFormat& format, bool useMultisampling) override
    {
        const std::vector<int> optionalAttribs
        {
            GLX_SAMPLE_BUFFERS, useMultisampling ? 1 : 0,
            GLX_SAMPLES,        format.multisamplingLevel
        };

        if (! tryChooseConfig (format, optionalAttribs) && ! tryChooseConfig (format, {}))
            return {};

        auto visualInfo = makeXFreePtr (glXGetVisualFromFBConfig (display, *bestConfig));

        if (visualInfo == nullptr)
            return {};

        return std::tuple { visualInfo->visual, visualInfo->depth };
    }

    bool createContext (Window window, void* contextToShareWith) override
    {
        XWindowSystemUtilities::ScopedXLock xLock;

        using CreateContextAttribs = GLXContext (*) (::Display*, GLXFBConfig, GLXContext, Bool, const int*);

        if (const auto createContextAttribs = (CreateContextAttribs) glXGetProcAddress ((const GLubyte*) "glXCreateContextAttribsARB"))
        {
           #if JUCE_DEBUG
            constexpr int contextFlags = GLX_CONTEXT_DEBUG_BIT_ARB;
           #else
            constexpr int contextFlags = 0;
           #endif

            std::vector<int> attribs { GLX_CONTEXT_FLAGS_ARB, contextFlags };

            if (version != OpenGLVersion{})
            {
                attribs.insert (attribs.end(),
                {
                    GLX_CONTEXT_MAJOR_VERSION_ARB, version.major,
                    GLX_CONTEXT_MINOR_VERSION_ARB, version.minor,
                    GLX_CONTEXT_PROFILE_MASK_ARB,  profile == OpenGLProfile::core ? GLX_CONTEXT_CORE_PROFILE_BIT_ARB
                                                                                  : GLX_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB,
                });
            }

            attribs.push_back (None);

            renderContext = createContextAttribs (display, *bestConfig, (GLXContext) contextToShareWith, True, attribs.data());
        }

        if (renderContext == nullptr)
            renderContext = glXCreateNewContext (display, *bestConfig, GLX_RGBA_TYPE, (GLXContext) contextToShareWith, True);

        if (renderContext == nullptr)
            return false;

        glxWindow = glXCreateWindow (display, *bestConfig, window, nullptr);
        return glxWindow != 0;
    }

    void destroyContext() override
    {
        XWindowSystemUtilities::ScopedXLock xLock;

        if (renderContext != nullptr)
            glXDestroyContext (display, std::exchange (renderContext, nullptr));

        if (glxWindow != 0)
            glXDestroyWindow (display, std::exchange (glxWindow, GLXWindow{}));
    }

    bool makeActive() const override
    {
        XWindowSystemUtilities::ScopedXLock xLock;
        return renderContext != nullptr
                 && glXMakeContextCurrent (display, glxWindow, glxWindow, renderContext);
    }

    bool isActive() const override
    {
        return glXGetCurrentContext() == renderContext && renderContext != nullptr;
    }

    static void deactivateCurrentContext()
    {
        if (auto* currentDisplay = glXGetCurrentDisplay())
        {
            XWindowSystemUtilities::ScopedXLock xLock;
            glXMakeContextCurrent (currentDisplay, None, None, nullptr);
        }
    }

    void swapBuffers() override
    {
        glXSwapBuffers (display, glxWindow);
    }

    void setSwapInterval (int numFramesPerSwap) override
    {
        using SwapIntervalEXT = void (*) (::Display*, GLXDrawable, int);

        if (const auto swapInterval = (SwapIntervalEXT) glXGetProcAddress ((const GLubyte*) "glXSwapIntervalEXT"))
        {
            XWindowSystemUtilities::ScopedXLock xLock;
            swapInterval (display, glxWindow, numFramesPerSwap);
        }
    }

    void* getRawContext() const override        { return renderContext; }

private:
    bool tryChooseConfig (const OpenGLPixelFormat& format, const std::vector<int>& optionalAttribs)
    {
        std::vector<int> allAttribs
        {
            GLX_X_RENDERABLE,     True,
            GLX_DRAWABLE_TYPE,    GLX_WINDOW_BIT,
            GLX_RENDER_TYPE,      GLX_RGBA_BIT,
            GLX_DOUBLEBUFFER,     True,
            GLX_RED_SIZE,         format.redBits,
            GLX_GREEN_SIZE,       format.greenBits,
            GLX_BLUE_SIZE,        format.blueBits,
            GLX_ALPHA_SIZE,       format.alphaBits,
            GLX_DEPTH_SIZE,       format.depthBufferBits,
            GLX_STENCIL_SIZE,     format.stencilBufferBits,
            GLX_ACCUM_RED_SIZE,   format.accumulationBufferRedBits,
            GLX_ACCUM_GREEN_SIZE, format.accumulationBufferGreenBits,
            GLX_ACCUM_BLUE_SIZE,  format.accumulationBufferBlueBits,
            GLX_ACCUM_ALPHA_SIZE, format.accumulationBufferAlphaBits
        };

        allAttribs.insert (allAttribs.end(), optionalAttribs.begin(), optionalAttribs.end());

        allAttribs.push_back (None);

        int numConfigs = 0;
        bestConfig = makeXFreePtr (glXChooseFBConfig (display,
                                                      X11Symbols::getInstance()->xDefaultScreen (display),
                                                      allAttribs.data(),
                                                      &numConfigs));

        return numConfigs > 0 && bestConfig != nullptr;
    }

    ::Display* display = nullptr;
    std::unique_ptr<GLXFBConfig, XFreeDeleter> bestConfig;
    GLXContext renderContext = nullptr;
    GLXWindow glxWindow = {};

    OpenGLVersion version{};
    OpenGLProfile profile{};
};

#endif

//==============================================================================
class OpenGLContext::NativeContext
{
private:
    struct DummyComponent  : public Component
    {
        explicit DummyComponent (NativeContext& nativeParentContext)
            : native (nativeParentContext)
        {
        }

        void handleCommandMessage (int commandId) override
        {
            if (commandId == 0)
                native.triggerRepaint();
        }

        NativeContext& native;
    };

public:
    NativeContext (Component& comp,
                   const OpenGLPixelFormat& cPixelFormat,
                   void* shareContext,
                   bool useMultisamplingIn,
                   API apiIn,
                   Version versionIn,
                   Profile profileIn)
        : component (comp),
          contextToShareWith (shareContext),
          dummy (*this)
    {
        display = XWindowSystem::getInstance()->getDisplay();

        surfaceContext = std::invoke ([&]() -> std::unique_ptr<LinuxGLSurfaceContext>
        {
           #if ! JUCE_OPENGL_ES
            if (getLinuxGLBackend() == LinuxGLBackend::glx)
            {
                // GLX only creates desktop OpenGL contexts
                jassert (apiIn == OpenGLAPI::openGL);
                return std::make_unique<GLXSurfaceContext> (display, versionIn, profileIn);
            }
           #endif

            return std::make_unique<EGLSurfaceContext> (display, apiIn, versionIn, profileIn);
        });

        XWindowSystemUtilities::ScopedXLock xLock;

        X11Symbols::getInstance()->xSync (display, False);

        const auto visual = surfaceContext->chooseConfig (cPixelFormat, useMultisamplingIn);

        if (! visual.has_value())
            return;

        const auto [xVisual, depth] = *visual;

        auto* peer = component.getPeer();
        jassert (peer != nullptr);

        auto windowH = (Window) peer->getNativeHandle();

        auto colourMap = X11Symbols::getInstance()->xCreateColormap (display, windowH, xVisual, AllocNone);

        XSetWindowAttributes swa;
        swa.colormap = colourMap;
        swa.border_pixel = 0;
        swa.event_mask = embeddedWindowEventMask;

        const auto physicalBounds = getPhysicalBounds();

        embeddedWindow = X11Symbols::getInstance()->xCreateWindow (display,
                                                                   windowH,
                                                                   physicalBounds.getX(),
                                                                   physicalBounds.getY(),
                                                                   (unsigned int) jmax (1, physicalBounds.getWidth()),
                                                                   (unsigned int) jmax (1, physicalBounds.getHeight()),
                                                                   0,
                                                                   depth,
                                                                   InputOutput,
                                                                   xVisual,
                                                                   CWBorderPixel | CWColormap | CWEventMask,
                                                                   &swa);

        peerListener.emplace (component, embeddedWindow);

        X11Symbols::getInstance()->xMapWindow (display, embeddedWindow);
        X11Symbols::getInstance()->xFreeColormap (display, colourMap);

        X11Symbols::getInstance()->xSync (display, False);

        juce_LinuxAddRepaintListener (peer, &dummy);

        constructorDidComplete = true;
    }

    ~NativeContext()
    {
        surfaceContext.reset();

        if (auto* peer = component.getPeer())
        {
            juce_LinuxRemoveRepaintListener (peer, &dummy);

            if (embeddedWindow != 0)
            {
                XWindowSystemUtilities::ScopedXLock xLock;

                X11Symbols::getInstance()->xUnmapWindow (display, embeddedWindow);
                X11Symbols::getInstance()->xDestroyWindow (display, embeddedWindow);
                X11Symbols::getInstance()->xSync (display, False);

                XEvent event;
                while (X11Symbols::getInstance()->xCheckWindowEvent (display,
                                                                     embeddedWindow,
                                                                     embeddedWindowEventMask,
                                                                     &event) == True)
                {
                }
            }
        }
    }

    InitResult initialiseOnRenderThread (OpenGLContext& c)
    {
        if (! surfaceContext->createContext (embeddedWindow, contextToShareWith))
            return InitResult::fatal;

        c.makeActive();
        context = &c;
        return InitResult::success;
    }

    void shutdownOnRenderThread()
    {
        context = nullptr;
        deactivateCurrentContext();
        surfaceContext->destroyContext();
    }

    bool makeActive() const noexcept
    {
        return surfaceContext->makeActive();
    }

    bool isActive() const noexcept
    {
        return surfaceContext->isActive();
    }

    static void deactivateCurrentContext()
    {
       #if ! JUCE_OPENGL_ES
        if (getLinuxGLBackend() == LinuxGLBackend::glx)
        {
            GLXSurfaceContext::deactivateCurrentContext();
            return;
        }
       #endif

        EGLSurfaceContext::deactivateCurrentContext();
    }

    void swapBuffers()
    {
        surfaceContext->swapBuffers();
    }

    Rectangle<int> getPhysicalBounds() const
    {
        if (auto* peer = component.getPeer())
        {
            const auto peerBounds = peer->getAreaCoveredBy (component);
            const auto physicalBounds = peerBounds.toDouble() * peer->getPlatformScaleFactor();
            return physicalBounds.toNearestInt();
        }

        return component.getBounds();
    }

    void updateWindowPosition()
    {
        const auto physicalBounds = getPhysicalBounds();

        XWindowSystemUtilities::ScopedXLock xLock;
        X11Symbols::getInstance()->xMoveResizeWindow (display,
                                                      embeddedWindow,
                                                      physicalBounds.getX(),
                                                      physicalBounds.getY(),
                                                      (unsigned int) jmax (1, physicalBounds.getWidth()),
                                                      (unsigned int) jmax (1, physicalBounds.getHeight()));
    }

    bool setSwapInterval (int numFramesPerSwap)
    {
        if (numFramesPerSwap == swapFrames)
            return true;

        swapFrames = numFramesPerSwap;
        surfaceContext->setSwapInterval (numFramesPerSwap);
        return true;
    }

    int getSwapInterval() const                 { return swapFrames; }
    bool createdOk() const noexcept             { return constructorDidComplete; }
    void* getRawContext() const noexcept        { return surfaceContext->getRawContext(); }
    GLuint getFrameBufferID() const noexcept    { return 0; }

    void triggerRepaint()
    {
        if (context != nullptr)
            context->triggerRepaint();
    }

    struct Locker
    {
        explicit Locker (NativeContext& ctx) : lock (ctx.mutex) {}
        const ScopedLock lock;
    };

private:
    static constexpr int embeddedWindowEventMask = ExposureMask | StructureNotifyMask;

    CriticalSection mutex;
    Component& component;

    std::unique_ptr<LinuxGLSurfaceContext> surfaceContext;

    Window embeddedWindow = {};

    std::optional<PeerListener> peerListener;

    int swapFrames = 0;
    void* contextToShareWith;

    OpenGLContext* context = nullptr;
    DummyComponent dummy;

    ::Display* display = nullptr;

    bool constructorDidComplete = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (NativeContext)
};

//==============================================================================
bool OpenGLHelpers::isContextActive()
{
   #if ! JUCE_OPENGL_ES
    if (getLinuxGLBackend() == LinuxGLBackend::glx)
        return glXGetCurrentContext() != nullptr;
   #endif

    return eglGetCurrentContext() != nullContext;
}

} // namespace juce
