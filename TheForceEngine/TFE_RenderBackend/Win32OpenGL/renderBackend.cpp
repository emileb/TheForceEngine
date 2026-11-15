#include <TFE_RenderBackend/renderBackend.h>
#include <TFE_RenderBackend/dynamicTexture.h>
#include <TFE_RenderBackend/textureGpu.h>
#include <TFE_RenderBackend/Win32OpenGL/openGL_Caps.h>
#include <TFE_Settings/settings.h>
#include <TFE_Ui/ui.h>
#include <TFE_Asset/imageAsset.h>	// For image saving, this should be refactored...
#include <TFE_System/profiler.h>
#include <TFE_PostProcess/blit.h>
#include <TFE_PostProcess/bloomThreshold.h>
#include <TFE_PostProcess/bloomDownsample.h>
#include <TFE_PostProcess/bloomMerge.h>
#include <TFE_PostProcess/postprocess.h>
#include "renderTarget.h"
#include "screenCapture.h"
#include <SDL.h>
#include "gl.h"
#include <stdio.h>
#include <assert.h>
#include <algorithm>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN 1
#include <Windows.h>
#undef min
#undef max

#pragma comment(lib, "opengl32.lib")
#pragma comment(lib, "sdl2.lib")
#endif

#if __ANDROID__
extern "C"
{
	// Live SDL/GL surface size in real pixels, excluding the system navigation bar and any
	// display cutout. The host updates these as the surface changes (rotation, nav-bar show/hide).
	extern int mobile_screen_width;
	extern int mobile_screen_height;
}
#endif

#ifdef USE_GLES
#include <dlfcn.h>

static void* LoadGLES2Proc(const char* name)
{
    static void* glesLib = NULL;

    if (!glesLib)
    {
        int flags = RTLD_LOCAL | RTLD_NOW;

        glesLib = dlopen("libGLESv2_CM.so", flags);
        if (!glesLib)
        {
            glesLib = dlopen("libGLESv2.so", flags);
        }
        if (!glesLib)
        {
            glesLib = dlopen("libGLESv2.so.2", flags);
        }
    }

    void* ret = NULL;
    ret = dlsym(glesLib, name);

    return ret;
}
#endif

namespace TFE_RenderBackend
{
	static const f32 c_tallScreenThreshold = 1.32f;	// 4:3 + epsilon.

	// On Android the SDL "window" and the desktop display mode report the full panel
	// resolution, but the GL surface we actually render into excludes the navigation bar and
	// any display cutout. Sizing the viewport / virtual display against the full resolution
	// pushes the game image off the visible surface (and skews the menu mouse mapping, which
	// the touch layer does in mobile_screen_* space). mobile_screen_* is the live surface
	// size the host gives us, so clamp the rendered/reported dimensions to it. Desktop and any
	// pre-surface state (size still 0) are left untouched. Mirrors the override the ImGui
	// frontend already applies in frontEndUi.cpp.
	static void clampToAndroidSurface(u32& width, u32& height)
	{
#if __ANDROID__
		if (mobile_screen_width > 0 && mobile_screen_height > 0)
		{
			width  = (u32)mobile_screen_width;
			height = (u32)mobile_screen_height;
		}
#endif
	}

	// Screenshot stuff... needs to be refactored.
	static char s_screenshotPath[TFE_MAX_PATH];
	static bool s_screenshotQueued = false;

#ifdef USE_GLES
	// Save thumbnails: a CPU snapshot of the software renderer's last indexed (8-bit palette)
	// framebuffer, taken in updateVirtualDisplay(). Used by captureScreenToMemory() because the GL
	// back buffer cannot be read back reliably on Android (see captureScreenToMemory()).
	static u8*    s_thumbIndices = nullptr;
	static size_t s_thumbIndicesCapacity = 0;
	static u32    s_thumbWidth = 0;
	static u32    s_thumbHeight = 0;

	// Save thumbnails for the GPU (hardware) renderer: a CPU RGBA snapshot of the virtual-display
	// render-target FBO, taken in swap() while the FBO is still fresh. On Android the FBO's color is
	// NOT preserved across SDL_GL_SwapWindow (tile memory is discarded), so reading it back the next
	// frame in captureScreenToMemory() returns black - hence the snapshot-at-render-time approach,
	// mirroring the software path above. Throttled, since a thumbnail need not be the exact frame.
	static u32*   s_thumbRGBA = nullptr;
	static size_t s_thumbRGBACapacity = 0;
	static u32    s_thumbRGBAWidth = 0;
	static u32    s_thumbRGBAHeight = 0;
#endif

	static WindowState m_windowState;
	static void* m_window;
	static DynamicTexture* s_virtualDisplay = nullptr;
	static DynamicTexture* s_palette = nullptr;
	static u32 s_paletteCpu[256];
	static TextureGpu* s_virtualRenderTexture = nullptr;
	static TextureGpu* s_materialRenderTexture = nullptr;
	static RenderTarget* s_virtualRenderTarget = nullptr;
	static ScreenCapture*  s_screenCapture = nullptr;

	static RenderTarget* s_copyTarget = nullptr;

	static u32 s_virtualWidth, s_virtualHeight;
	static u32 s_virtualWidthUi;
	static u32 s_virtualWidth3d;

	static bool s_widescreen = false;
	static bool s_asyncFrameBuffer = true;
	static bool s_gpuColorConvert = false;
	static bool s_useRenderTarget = false;
	static bool s_bloomEnable = false;
	static DisplayMode s_displayMode;
	static f32 s_clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	static u32 s_rtWidth, s_rtHeight;

	static Blit* s_postEffectBlit;
	static BloomThreshold* s_bloomTheshold;
	static BloomDownsample* s_bloomDownsample;
	static BloomMerge* s_bloomMerge;
	static std::vector<SDL_Rect> s_displayBounds;

	static SDL_Window* s_window = nullptr;

	void drawVirtualDisplay();
	void setupPostEffectChain(bool useDynamicTexture, bool useBloom);

	static GLuint s_globalVAO = 0;
	static bool s_isMacOS = false;

	static void printGLInfo(void)
	{
		const char* gl_ver = (const char *)glGetString(GL_VERSION);
		if (!gl_ver || glGetError() != GL_NO_ERROR)
		{
			TFE_System::logWrite(LOG_ERROR, "RenderBackend", "cannot get GL Version!");
			return;
		}
		const char* gl_ren = (const char *)glGetString(GL_RENDERER);
		TFE_System::logWrite(LOG_MSG, "RenderBackend", "GL Info: %s, %s", gl_ver, gl_ren);
	}

	bool isWindowMinimized()
	{
		return (SDL_GetWindowFlags(s_window) & SDL_WINDOW_MINIMIZED) != 0;
	}
		
	SDL_Window* createWindow(const WindowState& state)
	{
		u32 windowFlags = SDL_WINDOW_OPENGL;
		bool windowed = !(state.flags & WINFLAG_FULLSCREEN);
		s_isMacOS = (strcmp(SDL_GetPlatform(), "Mac OS X") == 0);

		TFE_Settings_Window* windowSettings = TFE_Settings::getWindowSettings();
		
		s32 x = windowSettings->x, y = windowSettings->y;
		s32 displayIndex = getDisplayIndex(x, y);
		assert(displayIndex >= 0);
		
		if (windowed)
		{
			y = std::max(32, y);
			windowSettings->y = y;
			windowFlags |= SDL_WINDOW_RESIZABLE;
		}
		else
		{
			MonitorInfo monitorInfo;
			getDisplayMonitorInfo(displayIndex, &monitorInfo);

			x = monitorInfo.x;
			y = monitorInfo.y;
			windowFlags |= SDL_WINDOW_BORDERLESS;
		}

		SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, true);

		if (s_isMacOS) {
			// macOS specific OpenGL context setup
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
		}

		TFE_System::logWrite(LOG_MSG, "RenderBackend", "SDL Videodriver: %s", SDL_GetCurrentVideoDriver());
		SDL_Window* window = nullptr;
		SDL_GLContext context = nullptr;
#ifdef USE_GLES
		if (!s_isMacOS)
		{
			// Request a GLES 3.0+ context first (the requested version is a minimum, so 3.1/3.2
			// devices still get their highest context). If the device/driver cannot provide a 3.x
			// context, fall back to GLES 2.0, which runs the software renderer + blit path only.
			// Pass --force_gles20 on the command line to force the GLES 2.0 fallback on 3.x hardware.
			// The attributes are set before each SDL_CreateWindow: SDL re-picks the EGLConfig from them
			// when it recreates the surface on resume, and a config that differs from the context's
			// fails the restore with EGL_BAD_MATCH on PowerVR (black screen after minimize).
			const bool forceGLES20 = (OpenGL_Caps::getForceGLESVersion() == 20);
			const int esMajors[] = { 3, 2 };
			for (int i = forceGLES20 ? 1 : 0; i < 2 && !context; i++)
			{
                SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 16);
                SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
                SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
                SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
                SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
                // Do NOT request a stencil buffer (SDL_GL_STENCIL_SIZE) on Android/GLES. It selects
                // an EGLConfig whose recreated window surface cannot be re-matched to the preserved
                // EGLContext after a minimize/restore, so SDL's android_egl_context_restore() fails
                // its SDL_GL_MakeCurrent (EGL_BAD_MATCH), silently builds a NEW context and pushes
                // SDL_RENDER_DEVICE_RESET - losing every GL object (game + ImGui go black, only the
                // immediate-mode touch overlay survives). The game renders into its own FBOs and only
                // blits to the back buffer, so no default-framebuffer stencil is needed here.
				SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
				SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, esMajors[i]);
				SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
				window = SDL_CreateWindow(state.name, x, y, state.width, state.height, windowFlags);
				if (!window)
				{
					TFE_System::logWrite(LOG_WARNING, "RenderBackend", "SDL_CreateWindow() failed for GLES %d: %s", esMajors[i], SDL_GetError());
					continue;
				}
				context = SDL_GL_CreateContext(window);
				if (context)
				{
					TFE_System::logWrite(LOG_MSG, "RenderBackend", "Created GLES %d.x context.", esMajors[i]);
				}
				else
				{
					SDL_DestroyWindow(window);
					window = nullptr;
				}
			}
			if (!window)
			{
				TFE_System::logWrite(LOG_ERROR, "RenderBackend", "No GLES window/context: %s", SDL_GetError());
				return nullptr;
			}
			s_window = window;
		}
		else
#endif
		{
			window = SDL_CreateWindow(state.name, x, y, state.width, state.height, windowFlags);
			if (!window)
			{
				TFE_System::logWrite(LOG_ERROR, "RenderBackend", "SDL_CreateWindow() failed: %s", SDL_GetError());
				return nullptr;
			}
			s_window = window;
			context = SDL_GL_CreateContext(window);
		}
		if (!context)
		{
			SDL_DestroyWindow(window);
			TFE_System::logWrite(LOG_ERROR, "RenderBackend", "SDL_GL_CreateContext() failed: %s", SDL_GetError());
			return nullptr;
		}

#ifdef USE_GLES
		int glver = gladLoadGLES2Loader((GLADloadproc)LoadGLES2Proc);
#else
		int glver = gladLoadGL((GLADloadfunc)SDL_GL_GetProcAddress);
#endif
		if (glver == 0)
		{
			TFE_System::logWrite(LOG_ERROR, "RenderBackend", "cannot initialize GLAD");
			SDL_GL_DeleteContext(context);
			SDL_DestroyWindow(window);
			return nullptr;
		}

		OpenGL_Caps::queryCapabilities();
		printGLInfo();
		int tier = OpenGL_Caps::getDeviceTier();
		TFE_System::logWrite(LOG_MSG, "RenderBackend", "OpenGL Device Tier: %d", tier);
		// GLES 2.0 devices only reach Tier 1 (GPU blit + software renderer); accept them. All other
		// backends require Tier 2 (GPU color conversion / GPU renderer).
		int minTier = 2;
#ifdef USE_GLES
		if (OpenGL_Caps::isGLES2()) { minTier = 1; }
#endif
		if (tier < minTier)
		{
			TFE_System::logWrite(LOG_ERROR, "RenderBackend", "Insufficient GL capabilities!");
			SDL_GL_DeleteContext(context);
			SDL_DestroyWindow(window);
			return nullptr;
		}

		//swap buffer at the monitors rate
		SDL_GL_SetSwapInterval((state.flags & WINFLAG_VSYNC) ? 1 : 0);

		MonitorInfo monitorInfo;
		getDisplayMonitorInfo(displayIndex, &monitorInfo);
		// High resolution displays (> 1080p) tend to be very high density, so increase the scale somewhat.
		s32 uiScale = 100;
		if (monitorInfo.h >= 2160) // 4k+
		{
			uiScale = 125 * monitorInfo.h / 1080;	// scale based on 1080p being the base.
		}
		else if (monitorInfo.h >= 1440) // 1440p
		{
			uiScale = 150;
		}

#if __ANDROID__
		// Scale the UI relative to the actual render resolution so ImGui does not overflow low
		// resolution screens. 250% is tuned for a 1080p-tall (landscape) display; scale down
		// proportionally on smaller screens and never exceed that tuned maximum.
		s32 drawableW = state.width, drawableH = state.height;
		SDL_GL_GetDrawableSize(window, &drawableW, &drawableH);
		const s32 refHeight = std::min(drawableW, drawableH);	// shorter side = height in landscape
		uiScale = std::min(250, std::max(100, 250 * refHeight / 1080));
#endif

    if (s_isMacOS) {
			// macOS specific setup:
			// Create and bind a global VAO for macOS
			glGenVertexArrays(1, &s_globalVAO);
			if (!s_globalVAO)
			{
				TFE_System::logWrite(LOG_ERROR, "RenderBackend", "Failed to create global VAO");
				SDL_DestroyWindow(window);
				return nullptr;
			}
			glBindVertexArray(s_globalVAO);

			// handle Retina displays
			s32 drawableWidth, drawableHeight;
			SDL_GL_GetDrawableSize(window, &drawableWidth, &drawableHeight);
			if (drawableWidth > state.width)
			{
				uiScale = (uiScale * drawableWidth) / state.width;
			}
		}

#ifndef _WIN32
		SDL_SetWindowFullscreen(window, windowed ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
#endif

		TFE_Ui::init(window, context, uiScale);
		return window;
	}
		
	bool init(const WindowState& state)
	{
		m_window = createWindow(state);
		m_windowState = state;
		// Render to the real surface, not the full panel (excludes nav bar / cutout on Android).
		clampToAndroidSurface(m_windowState.width, m_windowState.height);
		if (!m_window)
			return false;

		if (!TFE_PostProcess::init())
		{
			SDL_DestroyWindow((SDL_Window *)m_window);
			return false;
		}
		// TODO: Move effect creation into post effect system.
		s_postEffectBlit = new Blit();
		s_postEffectBlit->init();
		s_postEffectBlit->enableFeatures(BLIT_GPU_COLOR_CONVERSION);

		s_bloomTheshold = new BloomThreshold();
		s_bloomTheshold->init();

		s_bloomDownsample = new BloomDownsample();
		s_bloomDownsample->init();

		s_bloomMerge = new BloomMerge();
		s_bloomMerge->init();
		
		glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
#ifdef USE_GLES
		glClearDepthf(0.0f);
#else
		glClearDepth(0.0f);
#endif

		s_palette = new DynamicTexture();
		s_palette->create(256, 1, 2);

		s_screenCapture = new ScreenCapture();
		s_screenCapture->create(m_windowState.width, m_windowState.height, 4);

		TFE_RenderState::clear();

		return true;
	}

	void destroy()
	{
		if (s_isMacOS && s_globalVAO) {
			// Unbind and delete the global VAO for macOS
			glDeleteVertexArrays(1, &s_globalVAO);
			s_globalVAO = 0;
		}

		delete s_screenCapture;
		s_screenCapture = nullptr;

		// TODO: Move effect destruction into post effect system.
		s_postEffectBlit->destroy();
		delete s_postEffectBlit;
		s_postEffectBlit = nullptr;

		s_bloomTheshold->destroy();
		delete s_bloomTheshold;
		s_bloomTheshold = nullptr;

		s_bloomDownsample->destroy();
		delete s_bloomDownsample;
		s_bloomDownsample = nullptr;

		s_bloomMerge->destroy();
		delete s_bloomMerge;
		s_bloomMerge = nullptr;

		TFE_PostProcess::destroy();
		TFE_Ui::shutdown();

		delete s_virtualDisplay;
		delete s_virtualRenderTarget;
		delete s_virtualRenderTexture;
		delete s_materialRenderTexture;
		SDL_DestroyWindow((SDL_Window*)m_window);

		s_virtualDisplay = nullptr;
		s_virtualRenderTarget = nullptr;
		s_virtualRenderTexture = nullptr;
		s_materialRenderTexture = nullptr;
		m_window = nullptr;
	}

	bool getVsyncEnabled()
	{
		return SDL_GL_GetSwapInterval() > 0;
	}

	void enableVsync(bool enable)
	{
		SDL_GL_SetSwapInterval(enable ? 1 : 0);
	}

	void setClearColor(const f32* color)
	{
		glClearColor(color[0], color[1], color[2], color[3]);
#ifdef USE_GLES
		glClearDepthf(0.0f);
#else
		glClearDepth(0.0f);
#endif

		memcpy(s_clearColor, color, sizeof(f32) * 4);
	}
		
#ifdef USE_GLES
	// Snapshot the GPU (hardware) renderer's virtual-display FBO to a CPU buffer for save thumbnails.
	// Must run while the FBO is still fresh (Android discards its tile memory across the swap), so it
	// is called from swap() before the buffers are exchanged. Throttled - a thumbnail need not be the
	// exact current frame - to keep the per-frame readback cost negligible.
	static void snapshotThumbnailGPU()
	{
		if (!s_useRenderTarget || !s_virtualRenderTarget || !s_virtualWidth || !s_virtualHeight) { return; }

		static u32 s_thumbFrame = 0;
		if ((s_thumbFrame++ & 7) != 0) { return; }

		const u32    count = s_virtualWidth * s_virtualHeight;
		const size_t bytes = (size_t)count * 4;
		if (bytes > s_thumbRGBACapacity)
		{
			s_thumbRGBA = (u32*)realloc(s_thumbRGBA, bytes);
			s_thumbRGBACapacity = s_thumbRGBA ? bytes : 0;
		}
		if (!s_thumbRGBA) { return; }

		s_virtualRenderTarget->bind();
		if (!OpenGL_Caps::isGLES2()) { glReadBuffer(GL_COLOR_ATTACHMENT0); }
		glPixelStorei(GL_PACK_ALIGNMENT, 4);
		glReadPixels(0, 0, s_virtualWidth, s_virtualHeight, GL_RGBA, GL_UNSIGNED_BYTE, s_thumbRGBA);
		RenderTarget::unbind();
		glViewport(0, 0, m_windowState.width, m_windowState.height);

		s_thumbRGBAWidth  = s_virtualWidth;
		s_thumbRGBAHeight = s_virtualHeight;
	}
#endif

	void swap(bool blitVirtualDisplay)
	{
#ifdef USE_GLES
		// Capture the GPU-renderer FBO for save thumbnails while it is still valid (pre-swap).
		if (blitVirtualDisplay) { snapshotThumbnailGPU(); }
#endif
		// Blit the texture or render target to the screen.
		if (blitVirtualDisplay) { drawVirtualDisplay(); }
		else { glClear(GL_COLOR_BUFFER_BIT); }

		// Handle the UI.
		TFE_ZONE_BEGIN(systemUi, "System UI");
		if (TFE_Ui::isGuiFrameActive() && s_screenCapture->wantsToDrawGui()) { s_screenCapture->drawGui(); }
		TFE_Ui::render();
		// Reset the state due to UI changes.
		TFE_RenderState::clear();
		TFE_ZONE_END(systemUi);

		TFE_ZONE_BEGIN(swapGpu, "GPU Swap Buffers");
#ifdef __ANDROID__
		// On Android the host overlays touch controls between SDL_GL_SwapWindow's
		// EGL swap and our next frame, which mutates global GL state (program,
		// bound textures/buffers, blend/depth, viewport, FBO, ...). Snapshot the
		// state we depend on, swap, then restore so the next frame doesn't render
		// against the overlay's leftover bindings.
		GLint prevProgram = 0;
		GLint prevActiveTex = GL_TEXTURE0;
		GLint prevVAO = 0;
		GLint prevArrayBuf = 0;
		GLint prevElementBuf = 0;
		GLint prevDrawFBO = 0;
		GLint prevReadFBO = 0;
		GLint prevViewport[4] = { 0, 0, 0, 0 };
		GLint prevScissor[4] = { 0, 0, 0, 0 };
		GLboolean prevBlend = GL_FALSE;
		GLboolean prevDepthTest = GL_FALSE;
		GLboolean prevCullFace = GL_FALSE;
		GLboolean prevScissorTest = GL_FALSE;
		GLboolean prevDepthMask = GL_TRUE;
		GLboolean prevColorMask[4] = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
		const s32 c_savedTexUnits = 4;
		GLint prevTexBindings[c_savedTexUnits] = { 0 };

		// VAOs and separate draw/read framebuffer bindings are GLES 3.0+; on a GLES 2.0 context use
		// the single GL_FRAMEBUFFER binding and skip the (non-existent) VAO state entirely.
		const bool gles2 = OpenGL_Caps::isGLES2();
		glGetIntegerv(GL_CURRENT_PROGRAM, &prevProgram);
		glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActiveTex);
		if (!gles2) { glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prevVAO); }
		glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevArrayBuf);
		glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &prevElementBuf);
		if (gles2)
		{
			glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevDrawFBO);
			prevReadFBO = prevDrawFBO;
		}
		else
		{
			glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDrawFBO);
			glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevReadFBO);
		}
		glGetIntegerv(GL_VIEWPORT, prevViewport);
		glGetIntegerv(GL_SCISSOR_BOX, prevScissor);
		prevBlend       = glIsEnabled(GL_BLEND);
		prevDepthTest   = glIsEnabled(GL_DEPTH_TEST);
		prevCullFace    = glIsEnabled(GL_CULL_FACE);
		prevScissorTest = glIsEnabled(GL_SCISSOR_TEST);
		glGetBooleanv(GL_DEPTH_WRITEMASK, &prevDepthMask);
		glGetBooleanv(GL_COLOR_WRITEMASK, prevColorMask);
		for (s32 i = 0; i < c_savedTexUnits; i++)
		{
			glActiveTexture(GL_TEXTURE0 + i);
			glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTexBindings[i]);
		}
		// Clear any pending error before swap.
		(void)glGetError();

		SDL_GL_SwapWindow((SDL_Window*)m_window);

		// Restore in reverse order: bindings first, then enables, then masks.
		for (s32 i = 0; i < c_savedTexUnits; i++)
		{
			glActiveTexture(GL_TEXTURE0 + i);
			glBindTexture(GL_TEXTURE_2D, (GLuint)prevTexBindings[i]);
		}
		glActiveTexture((GLenum)prevActiveTex);
		glBindBuffer(GL_ARRAY_BUFFER, (GLuint)prevArrayBuf);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, (GLuint)prevElementBuf);
		if (gles2)
		{
			glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prevDrawFBO);
		}
		else
		{
			glBindVertexArray((GLuint)prevVAO);
			glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)prevDrawFBO);
			glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)prevReadFBO);
		}
		glUseProgram((GLuint)prevProgram);
		glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
		glScissor(prevScissor[0], prevScissor[1], prevScissor[2], prevScissor[3]);
		if (prevBlend)       glEnable(GL_BLEND);       else glDisable(GL_BLEND);
		if (prevDepthTest)   glEnable(GL_DEPTH_TEST);  else glDisable(GL_DEPTH_TEST);
		if (prevCullFace)    glEnable(GL_CULL_FACE);   else glDisable(GL_CULL_FACE);
		if (prevScissorTest) glEnable(GL_SCISSOR_TEST);else glDisable(GL_SCISSOR_TEST);
		glDepthMask(prevDepthMask);
		glColorMask(prevColorMask[0], prevColorMask[1], prevColorMask[2], prevColorMask[3]);
		// Discard any GL errors the overlay may have raised.
		(void)glGetError();
#else
		// Update the window.
		SDL_GL_SwapWindow((SDL_Window*)m_window);
#endif
		TFE_ZONE_END(swapGpu);

		if (s_screenshotQueued)
		{
			s_screenshotQueued = false;
			s_screenCapture->captureFrame(s_screenshotPath);
		}
		s_screenCapture->update();
	}

	void captureScreenToMemory(u32* mem)
	{
#ifdef USE_GLES
		// On Android the GL back buffer is undefined after SDL_GL_SwapWindow (EGL_BUFFER_DESTROYED)
		// and GL_FRONT cannot be read, so a GL read here returns garbage. Instead, rebuild the image
		// on the CPU from the snapshot of the software renderer's indexed framebuffer (captured in
		// updateVirtualDisplay) using the current palette - this is exactly what the blit shader shows,
		// is always valid, and the buffer is already top-down so no flip is needed.
		// Dimensions come from getCaptureDimensions() (virtual display size, not the window).
		if (!s_useRenderTarget && s_thumbIndices && s_thumbWidth && s_thumbHeight)
		{
			const u32 count = s_thumbWidth * s_thumbHeight;
			for (u32 i = 0; i < count; i++)
			{
				mem[i] = s_paletteCpu[s_thumbIndices[i]] | 0xFF000000;
			}
			return;
		}

		// OpenGL (GPU) renderer: serve the CPU snapshot of the render-target FBO taken in swap().
		// The FBO cannot be read here: on Android its color is discarded across SDL_GL_SwapWindow, so
		// by this point (top of the next frame) it reads back black. snapshotThumbnailGPU() copies it
		// while still fresh. glReadPixels row 0 is texture v0 = window-top, so it is already top-down
		// (no flip needed, same as the software path above).
		if (s_useRenderTarget && s_thumbRGBA && s_thumbRGBAWidth && s_thumbRGBAHeight)
		{
			const u32 count = s_thumbRGBAWidth * s_thumbRGBAHeight;
			for (u32 i = 0; i < count; i++)
			{
				mem[i] = s_thumbRGBA[i] | 0xFF000000;
			}
			return;
		}
#endif
		s_screenCapture->captureFrontBufferToMemory(mem);
	}

	void getCaptureDimensions(u32* width, u32* height)
	{
#ifdef USE_GLES
		// captureScreenToMemory() produces the virtual-display-sized image on GLES.
		if (!s_useRenderTarget && s_thumbIndices && s_thumbWidth && s_thumbHeight)
		{
			*width  = s_thumbWidth;
			*height = s_thumbHeight;
			return;
		}
		if (s_useRenderTarget && s_thumbRGBA && s_thumbRGBAWidth && s_thumbRGBAHeight)
		{
			*width  = s_thumbRGBAWidth;
			*height = s_thumbRGBAHeight;
			return;
		}
#endif
		*width  = m_windowState.width;
		*height = m_windowState.height;
	}

	void queueScreenshot(const char* screenshotPath)
	{
		strcpy(s_screenshotPath, screenshotPath);
		s_screenshotQueued = true;
	}
		
	void startGifRecording(const char* path, bool skipCountdown)
	{
		s_screenCapture->beginRecording(path, skipCountdown);
	}

	void stopGifRecording()
	{
		s_screenCapture->endRecording();
	}

	void updateSettings()
	{
		TFE_Settings_Window* windowSettings = TFE_Settings::getWindowSettings();
		if (!(m_windowState.flags & WINFLAG_FULLSCREEN))
		{
			SDL_GetWindowPosition((SDL_Window*)m_window, &windowSettings->x, &windowSettings->y);
		}
	}

	void resize(s32 width, s32 height)
	{
		TFE_Settings_Window* windowSettings = TFE_Settings::getWindowSettings();

		// SDL reports the full panel size here; clamp to the real surface (Android nav bar / cutout).
		u32 w = (u32)width, h = (u32)height;
		clampToAndroidSurface(w, h);

		m_windowState.width = w;
		m_windowState.height = h;

		windowSettings->width = w;
		windowSettings->height = h;
		if (!(m_windowState.flags & WINFLAG_FULLSCREEN))
		{
			m_windowState.baseWindowWidth = w;
			m_windowState.baseWindowHeight = h;

			windowSettings->baseWidth = w;
			windowSettings->baseHeight = h;
		}
		glViewport(0, 0, w, h);
		setupPostEffectChain(!s_useRenderTarget, s_bloomEnable);

		s_screenCapture->resize(w, h);
	}

	void enumerateDisplays()
	{
		// Get the displays and their bounds.
		s32 displayCount = SDL_GetNumVideoDisplays();
		s_displayBounds.resize(displayCount);
		for (s32 i = 0; i < displayCount; i++)
		{
			SDL_GetDisplayBounds(i, &s_displayBounds[i]);
		}
	}
		
	s32 getDisplayCount()
	{
		enumerateDisplays();
		return (s32)s_displayBounds.size();
	}

	s32 getDisplayIndex(s32 x, s32 y)
	{
		enumerateDisplays();

		// Then determine which display the window sits in.
		s32 displayIndex = -1;
		for (size_t i = 0; i < s_displayBounds.size(); i++)
		{
			if (x >= s_displayBounds[i].x && x < s_displayBounds[i].x + s_displayBounds[i].w &&
				y >= s_displayBounds[i].y && y < s_displayBounds[i].y + s_displayBounds[i].h)
			{
				displayIndex = s32(i);
				break;
			}
		}

		return displayIndex;
	}
		
	bool getDisplayMonitorInfo(s32 displayIndex, MonitorInfo* monitorInfo)
	{
		enumerateDisplays();
		if (displayIndex >= (s32)s_displayBounds.size())
		{
			return false;
		}

		monitorInfo->x = s_displayBounds[displayIndex].x;
		monitorInfo->y = s_displayBounds[displayIndex].y;
		monitorInfo->w = s_displayBounds[displayIndex].w;
		monitorInfo->h = s_displayBounds[displayIndex].h;
		return true;
	}

	f32 getDisplayRefreshRate()
	{
		s32 x, y;
		SDL_GetWindowPosition((SDL_Window*)m_window, &x, &y);
		s32 displayIndex = getDisplayIndex(x, y);
		if (displayIndex >= 0)
		{
			SDL_DisplayMode mode = { 0 };
			SDL_GetDesktopDisplayMode(displayIndex, &mode);
			return (f32)mode.refresh_rate;
		}
		return 0.0f;
	}

	void getCurrentMonitorInfo(MonitorInfo* monitorInfo)
	{
		TFE_Settings_Window* windowSettings = TFE_Settings::getWindowSettings();

		s32 x = windowSettings->x, y = windowSettings->y;
		s32 displayIndex = getDisplayIndex(x, y);
		assert(displayIndex >= 0);

		getDisplayMonitorInfo(displayIndex, monitorInfo);
	}

	void enableFullscreen(bool enable)
	{
		TFE_Settings_Window* windowSettings = TFE_Settings::getWindowSettings();
		windowSettings->fullscreen = enable;

		if (enable)
		{
			SDL_GetWindowPosition((SDL_Window*)m_window, &windowSettings->x, &windowSettings->y);
			s32 displayIndex = getDisplayIndex(windowSettings->x, windowSettings->y);
			if (displayIndex < 0)
			{
				displayIndex = 0;
				windowSettings->x = s_displayBounds[0].x;
				windowSettings->y = s_displayBounds[0].y + 32;
				windowSettings->baseWidth  = std::min(windowSettings->baseWidth,  (u32)s_displayBounds[0].w);
				windowSettings->baseHeight = std::min(windowSettings->baseHeight, (u32)s_displayBounds[0].h);
			}
			m_windowState.monitorWidth  = s_displayBounds[displayIndex].w;
			m_windowState.monitorHeight = s_displayBounds[displayIndex].h;

			m_windowState.flags |= WINFLAG_FULLSCREEN;

			SDL_RestoreWindow((SDL_Window*)m_window);
			SDL_SetWindowResizable((SDL_Window*)m_window, SDL_FALSE);
			SDL_SetWindowBordered((SDL_Window*)m_window, SDL_FALSE);

			SDL_SetWindowSize((SDL_Window*)m_window, m_windowState.monitorWidth, m_windowState.monitorHeight);
			SDL_SetWindowPosition((SDL_Window*)m_window, s_displayBounds[displayIndex].x, s_displayBounds[displayIndex].y);
		#ifndef _WIN32
			SDL_SetWindowFullscreen((SDL_Window*)m_window, SDL_WINDOW_FULLSCREEN_DESKTOP);
		#endif

			m_windowState.width  = m_windowState.monitorWidth;
			m_windowState.height = m_windowState.monitorHeight;
		}
		else
		{
			m_windowState.flags &= ~WINFLAG_FULLSCREEN;

		#ifndef _WIN32
			SDL_SetWindowFullscreen((SDL_Window*)m_window, 0);
		#endif
			SDL_RestoreWindow((SDL_Window*)m_window);
			SDL_SetWindowResizable((SDL_Window*)m_window, SDL_TRUE);
			SDL_SetWindowBordered((SDL_Window*)m_window, SDL_TRUE);

			SDL_SetWindowSize((SDL_Window*)m_window, m_windowState.baseWindowWidth, m_windowState.baseWindowHeight);
			SDL_SetWindowPosition((SDL_Window*)m_window, windowSettings->x, windowSettings->y);

			m_windowState.width  = m_windowState.baseWindowWidth;
			m_windowState.height = m_windowState.baseWindowHeight;
		}

		glViewport(0, 0, m_windowState.width, m_windowState.height);
		setupPostEffectChain(!s_useRenderTarget, s_bloomEnable);
		s_screenCapture->resize(m_windowState.width, m_windowState.height);
	}

	void clearWindow()
	{
		glClear(GL_COLOR_BUFFER_BIT);
	}

	void getDisplayInfo(DisplayInfo* displayInfo)
	{
		assert(displayInfo);

		displayInfo->width = m_windowState.width;
		displayInfo->height = m_windowState.height;
		// Report the live surface size so consumers (postprocess blit scale, the menu mouse
		// mapping, the renderer) stay in sync with the touch layer even between resizes.
		clampToAndroidSurface(displayInfo->width, displayInfo->height);
		displayInfo->refreshRate = (m_windowState.flags & WINFLAG_VSYNC) != 0 ? m_windowState.refreshRate : 0.0f;
	}

	bool recreateDisplay(bool setupPostFx)
	{
		if (s_virtualDisplay)
		{
			delete s_virtualDisplay;
		}
		if (s_virtualRenderTarget)
		{
			delete s_virtualRenderTarget;
		}
		// Sync issue?
		if (s_virtualRenderTexture)
		{
			delete s_virtualRenderTexture;
		}
		if (s_materialRenderTexture)
		{
			delete s_materialRenderTexture;
		}
		s_virtualDisplay = nullptr;
		s_virtualRenderTarget = nullptr;
		s_virtualRenderTexture = nullptr;
		s_materialRenderTexture = nullptr;

		bool result = false;
		if (s_useRenderTarget)
		{
			s_virtualRenderTarget = new RenderTarget();
			s_virtualRenderTexture = new TextureGpu();
			result = s_virtualRenderTexture->create(s_virtualWidth, s_virtualHeight);

			if (s_bloomEnable) // Output to two textures.
			{
				s_materialRenderTexture = new TextureGpu();
				result &= s_materialRenderTexture->create(s_virtualWidth, s_virtualHeight);

				TextureGpu* textures[] = { s_virtualRenderTexture, s_materialRenderTexture };
				result &= s_virtualRenderTarget->create(2, textures, true);
			}
			else
			{
				result &= s_virtualRenderTarget->create(1, &s_virtualRenderTexture, true);
			}

			// The renderer will handle this instead.
			s_postEffectBlit->disableFeatures(BLIT_GPU_COLOR_CONVERSION);
			if (s_bloomEnable)
			{
				s_postEffectBlit->enableFeatures(BLIT_BLOOM);
			}
			else
			{
				s_postEffectBlit->disableFeatures(BLIT_BLOOM);
			}
			if (setupPostFx) { setupPostEffectChain(false, s_bloomEnable); }
		}
		else
		{
			s_virtualDisplay = new DynamicTexture();
			if (s_gpuColorConvert)
			{
				s_postEffectBlit->enableFeatures(BLIT_GPU_COLOR_CONVERSION);
			}
			else
			{
				s_postEffectBlit->disableFeatures(BLIT_GPU_COLOR_CONVERSION);
			}
			s_postEffectBlit->disableFeatures(BLIT_BLOOM);
			if (setupPostFx) { setupPostEffectChain(true, false); }
			result = s_virtualDisplay->create(s_virtualWidth, s_virtualHeight, s_asyncFrameBuffer ? 2 : 1, s_gpuColorConvert ? DTEX_R8 : DTEX_RGBA8);
		}
		return result;
	}

	// New version of the function.
	bool createVirtualDisplay(const VirtualDisplayInfo& vdispInfo)
	{
		const TFE_Settings_Graphics* graphicsSettings = TFE_Settings::getGraphicsSettings();
		s_virtualWidth = vdispInfo.width;
		s_virtualHeight = vdispInfo.height;
		s_virtualWidthUi = vdispInfo.widthUi;
		s_virtualWidth3d = vdispInfo.width3d;
		s_displayMode = vdispInfo.mode;
		s_widescreen = (vdispInfo.flags & VDISP_WIDESCREEN) != 0;
		s_asyncFrameBuffer = (vdispInfo.flags & VDISP_ASYNC_FRAMEBUFFER) != 0;
		s_gpuColorConvert = (vdispInfo.flags & VDISP_GPU_COLOR_CONVERT) != 0;
		s_useRenderTarget = (vdispInfo.flags & VDISP_RENDER_TARGET) != 0;
		s_bloomEnable = graphicsSettings->bloomEnabled && s_useRenderTarget;

#ifdef USE_GLES
		if (OpenGL_Caps::isGLES2())
		{
			// GLES 2.0 supports the software renderer only. Render targets and bloom rely on GLES 3
			// features, so force them off. GPU color conversion is left as requested: it works on
			// GLES 2.0 via a single-channel index texture (GL_LUMINANCE, see textureGpu.cpp) plus the
			// palette lookup in the blit shader. Forcing it off here would mismatch the software
			// renderer (which still outputs 8-bit palette indices) against an RGBA8 display texture,
			// producing a horizontally-squashed, mis-colored image.
			s_useRenderTarget = false;
			s_bloomEnable     = false;
		}
#endif

		return recreateDisplay(true);
	}

	u32 getVirtualDisplayWidth2D()
	{
		return s_virtualWidthUi;
	}

	u32 getVirtualDisplayWidth3D()
	{
		return s_virtualWidth3d;
	}

	u32 getVirtualDisplayHeight()
	{
		return s_virtualHeight;
	}

	u32 getVirtualDisplayOffset2D()
	{
		if (s_virtualWidth <= s_virtualWidthUi) { return 0; }
		return (s_virtualWidth - s_virtualWidthUi) >> 1;
	}

	u32 getVirtualDisplayOffset3D()
	{
		if (s_virtualWidth <= s_virtualWidth3d) { return 0; }
		return (s_virtualWidth - s_virtualWidth3d) >> 1;
	}

	void* getVirtualDisplayGpuPtr()
	{
		return (void*)(iptr)s_virtualDisplay->getTexture()->getHandle();
	}

	bool getWidescreen()
	{
		return s_widescreen;
	}

	bool getFrameBufferAsync()
	{
		return s_asyncFrameBuffer;
	}

	bool getGPUColorConvert()
	{
		return s_gpuColorConvert;
	}

	bool supportsGpuRenderer()
	{
		return OpenGL_Caps::deviceSupportsGpuRenderer();
	}

	void updateVirtualDisplay(const void* buffer, size_t size)
	{
		TFE_ZONE("Update Virtual Display");
		if (s_virtualDisplay)
		{
			s_virtualDisplay->update(buffer, size);
#ifdef USE_GLES
			// Snapshot the indexed CPU framebuffer for save thumbnails (see captureScreenToMemory()).
			// Only the 8-bit (GPU color-convert) path is handled; that is what the classic renderer uses.
			if (size == (size_t)s_virtualWidth * s_virtualHeight)
			{
				if (size > s_thumbIndicesCapacity)
				{
					s_thumbIndices = (u8*)realloc(s_thumbIndices, size);
					s_thumbIndicesCapacity = s_thumbIndices ? size : 0;
				}
				if (s_thumbIndices)
				{
					memcpy(s_thumbIndices, buffer, size);
					s_thumbWidth  = s_virtualWidth;
					s_thumbHeight = s_virtualHeight;
				}
			}
#endif
		}
	}

	void bindVirtualDisplay()
	{
		if (s_virtualRenderTarget)
		{
			s_virtualRenderTarget->bind();
		}
	}

	void clearVirtualDisplay(f32* color, bool clearColor)
	{
		if (s_virtualDisplay)
		{
			// TODO
		}
		else if (s_virtualRenderTarget)
		{
			s_virtualRenderTarget->clear(color, 1.0f, 0, clearColor);
		}
	}

	void copyToVirtualDisplay(RenderTargetHandle src)
	{
		RenderTarget::copy(s_virtualRenderTarget, (RenderTarget*)src);
	}
		
	void copyBackbufferToRenderTarget(RenderTargetHandle dst)
	{
		s_copyTarget = (RenderTarget*)dst;
	}

	void setPalette(const u32* palette)
	{
		if (palette && getGPUColorConvert())
		{
			TFE_ZONE("Update Palette");
			s_palette->update(palette, 256 * sizeof(u32));
		}
		memcpy(s_paletteCpu, palette, 256 * sizeof(u32));
	}

	const u32* getPalette()
	{
		return s_paletteCpu;
	}

	const TextureGpu* getPaletteTexture()
	{
		return s_palette->getTexture();
	}

	void setColorCorrection(bool enabled, const ColorCorrection* color/* = nullptr*/, bool bloomChanged/* = false*/)
	{
		if (bloomChanged)
		{
			TFE_Settings_Graphics* graphicsSettings = TFE_Settings::getGraphicsSettings();
			s_bloomEnable = graphicsSettings->bloomEnabled && s_useRenderTarget;
			recreateDisplay(false);
		}

		if (s_postEffectBlit->featureEnabled(BLIT_GPU_COLOR_CORRECTION) != enabled || bloomChanged)
		{
			if (enabled) { s_postEffectBlit->enableFeatures(BLIT_GPU_COLOR_CORRECTION); }
			else { s_postEffectBlit->disableFeatures(BLIT_GPU_COLOR_CORRECTION); }

			setupPostEffectChain(!s_useRenderTarget, s_bloomEnable);
		}

		if (color)
		{
			s_postEffectBlit->setColorCorrectionParameters(color);
		}
	}

	void drawVirtualDisplay()
	{
		TFE_ZONE("Draw Virtual Display");
		if (!s_virtualDisplay && !s_virtualRenderTarget) { return; }

		// Only clear if (1) s_virtualDisplay == null or (2) s_displayMode != DMODE_STRETCH
		if (s_displayMode != DMODE_STRETCH)
		{
			glClear(GL_COLOR_BUFFER_BIT);
		}
		TFE_PostProcess::execute();
	}

	// GPU commands
	// core gpu functionality for UI and editor.
	// Render target.
	RenderTargetHandle createRenderTarget(u32 width, u32 height, bool hasDepthBuffer)
	{
		RenderTarget* newTarget = new RenderTarget();
		TextureGpu* texture = new TextureGpu();
		texture->create(width, height);
		newTarget->create(1, &texture, hasDepthBuffer);

		return RenderTargetHandle(newTarget);
	}

	void freeRenderTarget(RenderTargetHandle handle)
	{
		if (!handle) { return; }

		RenderTarget* renderTarget = (RenderTarget*)handle;
		delete renderTarget->getTexture();
		delete renderTarget;
	}

	void bindRenderTarget(RenderTargetHandle handle)
	{
		RenderTarget* renderTarget = (RenderTarget*)handle;
		renderTarget->bind();

		const TextureGpu* texture = renderTarget->getTexture();
		s_rtWidth = texture->getWidth();
		s_rtHeight = texture->getHeight();
	}

	void clearRenderTarget(RenderTargetHandle handle, const f32* clearColor, f32 clearDepth)
	{
		RenderTarget* renderTarget = (RenderTarget*)handle;
		renderTarget->clear(clearColor, clearDepth);
		setClearColor(s_clearColor);
	}

	void clearRenderTargetDepth(RenderTargetHandle handle, f32 clearDepth)
	{
		RenderTarget* renderTarget = (RenderTarget*)handle;
		renderTarget->clearDepth(clearDepth);
	}

	void copyRenderTarget(RenderTargetHandle dst, RenderTargetHandle src)
	{
		if (!dst || !src) { return; }
		RenderTarget::copy((RenderTarget*)dst, (RenderTarget*)src);
	}

	void unbindRenderTarget()
	{
		RenderTarget::unbind();
		glViewport(0, 0, m_windowState.width, m_windowState.height);

		if (s_copyTarget)
		{
			RenderTarget::copyBackbufferToTarget(s_copyTarget);
			s_copyTarget = nullptr;
		}
	}

	void setViewport(s32 x, s32 y, s32 w, s32 h)
	{
		glViewport(x, y, w, h);
	}

	void setScissorRect(bool enable, s32 x, s32 y, s32 w, s32 h)
	{
		if (enable)
		{
			glScissor(x, y, w, h);
			glEnable(GL_SCISSOR_TEST);
		}
		else
		{
			glDisable(GL_SCISSOR_TEST);
		}
	}

	const TextureGpu* getRenderTargetTexture(RenderTargetHandle rtHandle)
	{
		RenderTarget* renderTarget = (RenderTarget*)rtHandle;
		return renderTarget->getTexture();
	}

	void getRenderTargetDim(RenderTargetHandle rtHandle, u32* width, u32* height)
	{
		RenderTarget* renderTarget = (RenderTarget*)rtHandle;
		const TextureGpu* texture = renderTarget->getTexture();
		*width = texture->getWidth();
		*height = texture->getHeight();
	}

	TextureGpu* createTexture(u32 width, u32 height, TexFormat format)
	{
		TextureGpu* texture = new TextureGpu();
		texture->create(width, height, format);
		return texture;
	}

	TextureGpu* createTextureArray(u32 width, u32 height, u32 layers, u32 channels, u32 mipCount)
	{
		TextureGpu* texture = new TextureGpu();
		texture->createArray(width, height, layers, channels, mipCount);
		return texture;
	}

	// Create a GPU version of a texture, assumes RGBA8 and returns a GPU handle.
	TextureGpu* createTexture(u32 width, u32 height, const u32* data, MagFilter magFilter)
	{
		TextureGpu* texture = new TextureGpu();
		texture->createWithData(width, height, data, magFilter);
		return texture;
	}

	void freeTexture(TextureGpu* texture)
	{
		if (!texture) { return; }
		delete texture;
	}

	void getTextureDim(TextureGpu* texture, u32* width, u32* height)
	{
		*width = texture->getWidth();
		*height = texture->getHeight();
	}

	void* getGpuPtr(const TextureGpu* texture)
	{
		return (void*)(iptr)texture->getHandle();
	}

	void drawIndexedTriangles(u32 triCount, u32 indexStride, u32 indexStart)
	{
		glDrawElements(GL_TRIANGLES, triCount * 3, indexStride == 4 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, (void*)(iptr)(indexStart * indexStride));
	}

	void drawLines(u32 lineCount)
	{
		glDrawArrays(GL_LINES, 0, lineCount * 2);
	}

	static u32 s_bloomBufferCount = 0;
	static RenderTarget* s_bloomTargets[16] = { 0 };
	static TextureGpu* s_bloomTextures[16] = { 0 };

	void setupBloomStages()
	{
		// Free existing buffers...
		for (u32 i = 0; i < s_bloomBufferCount; i++)
		{
			delete s_bloomTargets[i];
			delete s_bloomTextures[i];
			s_bloomTargets[i] = nullptr;
			s_bloomTextures[i] = nullptr;
		}
		s_bloomBufferCount = 0;

		// Create new textures and stages.
		const TextureGpu* baseTex = s_virtualRenderTarget->getTexture();
		u32 width  = baseTex->getWidth()/2;
		u32 height = baseTex->getHeight()/2;

		// Threshold.
		s32 index = s_bloomBufferCount;
		s_bloomBufferCount++;

		s_bloomTextures[index] = new TextureGpu();
		s_bloomTextures[index]->create(width, height, TexFormat::TEX_RGBAF16, false, MAG_FILTER_LINEAR);
		s_bloomTargets[index] = new RenderTarget();
		s_bloomTargets[index]->create(1, &s_bloomTextures[index], false);

		const PostEffectInput bloomTresholdInputs[] =
		{
			{ PTYPE_TEXTURE, (void*)s_virtualRenderTarget->getTexture(0) },
			{ PTYPE_TEXTURE, (void*)s_virtualRenderTarget->getTexture(1) },
		};
		TFE_PostProcess::appendEffect(s_bloomTheshold, TFE_ARRAYSIZE(bloomTresholdInputs), bloomTresholdInputs, s_bloomTargets[index], 0, 0, width, height, true);

		// Downscale.
		while (s_bloomBufferCount < 8 && width > 8 && height > 8)
		{
			s32 index = s_bloomBufferCount;
			s_bloomBufferCount++;

			width  >>= 1;
			height >>= 1;
			s_bloomTextures[index] = new TextureGpu();
			s_bloomTextures[index]->create(width, height, TexFormat::TEX_RGBAF16, false, MAG_FILTER_LINEAR);
			s_bloomTargets[index] = new RenderTarget();
			s_bloomTargets[index]->create(1, &s_bloomTextures[index], false);

			const PostEffectInput bloomDownsampleInputs[] =
			{
				{ PTYPE_TEXTURE, (void*)s_bloomTextures[index - 1] },
			};
			TFE_PostProcess::appendEffect(s_bloomDownsample, TFE_ARRAYSIZE(bloomDownsampleInputs), bloomDownsampleInputs, s_bloomTargets[index], 0, 0, width, height);
		}

		// Upscale and Merge.
		s32 end = s_bloomBufferCount - 1;
		for (s32 i = end; i > 0; i--)
		{
			width  = s_bloomTextures[i - 1]->getWidth();
			height = s_bloomTextures[i - 1]->getHeight();

			s32 index = s_bloomBufferCount;
			s_bloomBufferCount++;

			s_bloomTextures[index] = new TextureGpu();
			s_bloomTextures[index]->create(width, height, TexFormat::TEX_RGBAF16, false, MAG_FILTER_LINEAR);
			s_bloomTargets[index] = new RenderTarget();
			s_bloomTargets[index]->create(1, &s_bloomTextures[index], false);

			const PostEffectInput bloomMergeInputs[] =
			{
				{ PTYPE_TEXTURE, (void*)s_bloomTextures[i - 1] },
				{ PTYPE_TEXTURE, s_bloomTextures[index - 1] },
			};
			TFE_PostProcess::appendEffect(s_bloomMerge, TFE_ARRAYSIZE(bloomMergeInputs), bloomMergeInputs, s_bloomTargets[index], 0, 0, width, height);
		}

		// Final result is in s_bloomTargets[s_bloomBufferCount-1]
	}

	// A quick way of toggling the bloom, but just for the final blit.
	void bloomPostEnable(bool enable)
	{
		if (!s_bloomEnable) { return; }
		if (enable) { s_postEffectBlit->enableFeatures(BLIT_BLOOM); }
		else        { s_postEffectBlit->disableFeatures(BLIT_BLOOM); }
	}

	// Setup the Post effect chain based on current settings.
	// TODO: Move out of render backend since this should be independent of the backend.
	void setupPostEffectChain(bool useDynamicTexture, bool useBloom)
	{
		s32 x = 0, y = 0;
		s32 w = m_windowState.width;
		s32 h = m_windowState.height;
		f32 aspect = f32(w) / f32(h);

		if (s_displayMode == DMODE_ASPECT_CORRECT && aspect > c_tallScreenThreshold && !s_widescreen)
		{
			// Calculate width based on height.
			w = 4 * m_windowState.height / 3;
			h = m_windowState.height;

			// pillarbox
			x = std::max(0, ((s32)m_windowState.width - w) / 2);
		}
		else if (s_displayMode == DMODE_ASPECT_CORRECT && (!s_widescreen || aspect <= c_tallScreenThreshold))
		{
			// Disable widescreen.
			s_widescreen = false;
			TFE_Settings::getGraphicsSettings()->widescreen = false;

			// Calculate height based on width.
			h = 3 * m_windowState.width / 4;
			w = m_windowState.width;

			// letterbox
			y = std::max(0, ((s32)m_windowState.height - h) / 2);
		}
		TFE_PostProcess::clearEffectStack();

		if (useDynamicTexture)
		{
			const PostEffectInput blitInputs[] =
			{
				{ PTYPE_DYNAMIC_TEX, s_virtualDisplay },
				{ PTYPE_DYNAMIC_TEX, s_palette }
			};
			TFE_PostProcess::appendEffect(s_postEffectBlit, TFE_ARRAYSIZE(blitInputs), blitInputs, nullptr, x, y, w, h);
		}
		else if (useBloom)
		{
			setupBloomStages();

			const PostEffectInput blitInputs[] =
			{
				{ PTYPE_TEXTURE, (void*)s_virtualRenderTarget->getTexture(0) },
				{ PTYPE_TEXTURE, (void*)s_bloomTextures[s_bloomBufferCount-1] },
				{ PTYPE_DYNAMIC_TEX, s_palette }
			};
			TFE_PostProcess::appendEffect(s_postEffectBlit, TFE_ARRAYSIZE(blitInputs), blitInputs, nullptr, x, y, w, h);
		}
		else
		{
			const PostEffectInput blitInputs[] =
			{
				{ PTYPE_TEXTURE, (void*)s_virtualRenderTarget->getTexture() },
				{ PTYPE_DYNAMIC_TEX, s_palette }
			};
			TFE_PostProcess::appendEffect(s_postEffectBlit, TFE_ARRAYSIZE(blitInputs), blitInputs, nullptr, x, y, w, h);
		}
	}

	void bindGlobalVAO(void)
	{
		if (s_isMacOS) {
			glBindVertexArray(s_globalVAO);
		}
	}
}  // namespace
