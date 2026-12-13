/* SPDX-License-Identifier: BSD-2-Clause */
#include "rlawt.h"

#include <EGL/eglext.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <wayland-egl.h>

// JBR owns the display and top-level surface. Each context owns a subsurface.
typedef struct {
  jclass toolkit, peer, subsurface;
  jmethodID lock, unlock, getToplevel, getLocation, getSurface;
  jmethodID toPosition, toSize, toPixels;
  jmethodID newChild, setSize, getPointer, commit, dispose;
  jfieldID componentPeer, width, height, x, y, subsurfacePtr;
} JBR;

typedef struct {
  int x, y, width, height;
  int pixelWidth, pixelHeight;
} WindowBounds;

typedef struct {
  jobject parent, child;
  struct wl_subsurface *subsurface;
  struct wl_egl_window *window;
  EGLSurface surface;
  WindowBounds bounds;
} WindowSurface;

typedef struct WaylandContext {
  JBR jbr;
  struct wl_display *connection;
  WindowSurface window;
  EGLDisplay display;
  EGLConfig config;
  int interval;
} WaylandContext;

void rlawtThrow(JNIEnv *env, const char *msg) {
  if (!(*env)->ExceptionCheck(env)) {
    jclass class = (*env)->FindClass(env, "java/lang/RuntimeException");
    if (class) {
      (*env)->ThrowNew(env, class, msg);
    }
  }
}

static bool eglError(JNIEnv *env, const char *operation) {
  char message[128];
  snprintf(message, sizeof(message), "%s failed (EGL error %#x)", operation,
           eglGetError());
  rlawtThrow(env, message);
  return false;
}

static jclass globalClass(JNIEnv *env, const char *name) {
  jclass cls = (*env)->FindClass(env, name);
  return cls ? (*env)->NewGlobalRef(env, cls) : NULL;
}

// Use JBR internals because JAWT doesn't expose Wayland surfaces.
static bool initJBR(JNIEnv *env, WaylandContext *wl) {
  JBR *j = &wl->jbr;
#define REQUIRE(expr)                                                          \
  do {                                                                         \
    if (!(expr))                                                               \
      return false;                                                            \
  } while (0)
  REQUIRE(j->toolkit = globalClass(env, "sun/awt/SunToolkit"));
  REQUIRE(j->peer = globalClass(env, "sun/awt/wl/WLComponentPeer"));
  REQUIRE(j->subsurface = globalClass(env, "sun/awt/wl/WLSubSurface"));
  jclass component = (*env)->FindClass(env, "java/awt/Component");
  REQUIRE(component);
  jclass point = (*env)->FindClass(env, "java/awt/Point");
  REQUIRE(point);
  REQUIRE(j->componentPeer = (*env)->GetFieldID(
              env, component, "peer", "Ljava/awt/peer/ComponentPeer;"));
  REQUIRE(j->width = (*env)->GetFieldID(env, component, "width", "I"));
  REQUIRE(j->height = (*env)->GetFieldID(env, component, "height", "I"));
  REQUIRE(j->x = (*env)->GetFieldID(env, point, "x", "I"));
  REQUIRE(j->y = (*env)->GetFieldID(env, point, "y", "I"));
  REQUIRE(j->lock =
              (*env)->GetStaticMethodID(env, j->toolkit, "awtLock", "()V"));
  REQUIRE(j->unlock =
              (*env)->GetStaticMethodID(env, j->toolkit, "awtUnlock", "()V"));
  REQUIRE(j->getToplevel = (*env)->GetStaticMethodID(
              env, j->peer, "getToplevelFor",
              "(Ljava/awt/Component;)Ljava/awt/Window;"));
  REQUIRE(j->getLocation = (*env)->GetStaticMethodID(
              env, j->peer, "getRelativeLocation",
              "(Ljava/awt/Component;Ljava/awt/Window;)Ljava/awt/Point;"));
  REQUIRE(j->getSurface = (*env)->GetMethodID(env, j->peer, "getSurface",
                                              "()Lsun/awt/wl/WLMainSurface;"));
  REQUIRE(j->toPosition = (*env)->GetMethodID(
              env, j->peer, "javaUnitsToSurfaceUnits", "(I)I"));
  REQUIRE(j->toSize = (*env)->GetMethodID(env, j->peer,
                                          "javaUnitsToSurfaceSize", "(I)I"));
  REQUIRE(j->toPixels = (*env)->GetMethodID(env, j->peer,
                                            "javaUnitsToBufferUnits", "(I)I"));
  REQUIRE(j->newChild = (*env)->GetMethodID(env, j->subsurface, "<init>",
                                            "(Lsun/awt/wl/WLMainSurface;II)V"));
  REQUIRE(j->subsurfacePtr =
              (*env)->GetFieldID(env, j->subsurface, "wlSubSurfacePtr", "J"));
  REQUIRE(j->dispose =
              (*env)->GetMethodID(env, j->subsurface, "dispose", "()V"));

  jclass surface = (*env)->FindClass(env, "sun/awt/wl/WLSurface");
  REQUIRE(surface);
  REQUIRE(j->getPointer =
              (*env)->GetMethodID(env, surface, "getWlSurfacePtr", "()J"));
  REQUIRE(j->setSize = (*env)->GetMethodID(env, surface, "setSize", "(II)V"));
  REQUIRE(j->commit = (*env)->GetMethodID(env, surface, "commit", "()V"));

  jclass display = (*env)->FindClass(env, "sun/awt/wl/WLDisplay");
  REQUIRE(display);
  jmethodID getInstance = (*env)->GetStaticMethodID(env, display, "getInstance",
                                                    "()Lsun/awt/wl/WLDisplay;");
  REQUIRE(getInstance);
  jmethodID getDisplay =
      (*env)->GetMethodID(env, display, "getDisplayPtr", "()J");
  REQUIRE(getDisplay);
#undef REQUIRE
  jobject instance = (*env)->CallStaticObjectMethod(env, display, getInstance);
  if ((*env)->ExceptionCheck(env) || !instance) {
    return false;
  }
  wl->connection =
      (struct wl_display *)(*env)->CallLongMethod(env, instance, getDisplay);
  return !(*env)->ExceptionCheck(env) && wl->connection;
}

// Clear pending exceptions before calling Java during cleanup.
static jthrowable takeException(JNIEnv *env) {
  jthrowable error = (*env)->ExceptionOccurred(env);
  if (error) {
    (*env)->ExceptionClear(env);
  }
  return error;
}

static void restoreException(JNIEnv *env, jthrowable error) {
  if (error) {
    (*env)->ExceptionClear(env);
    (*env)->Throw(env, error);
  }
}

static bool lockAWT(JNIEnv *env, JBR *j) {
  (*env)->CallStaticVoidMethod(env, j->toolkit, j->lock);
  return !(*env)->ExceptionCheck(env);
}

static bool unlockAWT(JNIEnv *env, JBR *j) {
  jthrowable error = takeException(env);
  (*env)->CallStaticVoidMethod(env, j->toolkit, j->unlock);
  restoreException(env, error);
  return !(*env)->ExceptionCheck(env);
}

static bool initEGL(JNIEnv *env, AWTContext *ctx) {
  WaylandContext *wl = ctx->wayland;
  wl->display =
      eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, wl->connection, NULL);
  if (!wl->display || !eglInitialize(wl->display, NULL, NULL)) {
    return eglError(env, "initialize Wayland EGL display");
  }

  if (!eglBindAPI(EGL_OPENGL_API)) {
    return eglError(env, "bind desktop OpenGL");
  }

  const EGLint attrs[] = {EGL_SURFACE_TYPE,
                          EGL_WINDOW_BIT,
                          EGL_RENDERABLE_TYPE,
                          EGL_OPENGL_BIT,
                          EGL_RED_SIZE,
                          8,
                          EGL_GREEN_SIZE,
                          8,
                          EGL_BLUE_SIZE,
                          8,
                          EGL_ALPHA_SIZE,
                          ctx->alphaDepth,
                          EGL_DEPTH_SIZE,
                          ctx->depthDepth,
                          EGL_STENCIL_SIZE,
                          ctx->stencilDepth,
                          EGL_SAMPLE_BUFFERS,
                          ctx->multisamples > 0,
                          EGL_SAMPLES,
                          ctx->multisamples,
                          EGL_NONE};
  EGLint count;
  if (!eglChooseConfig(wl->display, attrs, &wl->config, 1, &count)) {
    return eglError(env, "choose EGL window config");
  }

  if (!count) {
    rlawtThrow(env, "no EGL window config matches the requested pixel format");
    return false;
  }

  const EGLint contextAttrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
  ctx->context =
      eglCreateContext(wl->display, wl->config, EGL_NO_CONTEXT, contextAttrs);
  if (!ctx->context) {
    return eglError(env, "create desktop OpenGL context");
  }

  wl->interval = 1;
  return true;
}

static bool bindSurface(JNIEnv *env, AWTContext *ctx, EGLSurface surface) {
  if (!eglBindAPI(EGL_OPENGL_API) ||
      !eglMakeCurrent(ctx->wayland->display, surface, surface,
                      surface ? ctx->context : EGL_NO_CONTEXT)) {
    return eglError(env, "make EGL context current");
  }
  return true;
}

static void destroyWindow(JNIEnv *env, WaylandContext *wl, WindowSurface *win) {
  if (win->surface) {
    eglDestroySurface(wl->display, win->surface);
  }

  if (win->window) {
    wl_egl_window_destroy(win->window);
  }

  if (win->child) {
    JBR *j = &wl->jbr;
    jthrowable error = takeException(env);
    if (lockAWT(env, j)) {
      (*env)->CallVoidMethod(env, win->child, j->dispose);
      unlockAWT(env, j);
    }

    restoreException(env, error);
    (*env)->DeleteGlobalRef(env, win->child);
    wl_display_flush(wl->connection);
  }

  (*env)->DeleteGlobalRef(env, win->parent);
}

static jobject getBounds(JNIEnv *env, AWTContext *ctx, WindowBounds *bounds) {
  JBR *j = &ctx->wayland->jbr;
  jobject component = ctx->component;
  jobject top =
      (*env)->CallStaticObjectMethod(env, j->peer, j->getToplevel, component);
  if ((*env)->ExceptionCheck(env) || !top) {
    return NULL;
  }

  jobject peer = (*env)->GetObjectField(env, top, j->componentPeer);
  if (!peer) {
    return NULL;
  }

  if (!(*env)->IsInstanceOf(env, peer, j->peer)) {
    rlawtThrow(env, "incompatible JBR Wayland window peer");
    return NULL;
  }

  jobject pos = (*env)->CallStaticObjectMethod(env, j->peer, j->getLocation,
                                               component, top);
  if ((*env)->ExceptionCheck(env) || !pos) {
    return NULL;
  }

  // Wayland uses surface units. EGL uses pixels rounded down to match RuneLite.
  int width = (*env)->GetIntField(env, component, j->width);
  int height = (*env)->GetIntField(env, component, j->height);
#define CONVERT(field, method, value)                                          \
  do {                                                                         \
    bounds->field = (*env)->CallIntMethod(env, peer, j->method, value);        \
    if ((*env)->ExceptionCheck(env))                                           \
      return NULL;                                                             \
  } while (0)
  CONVERT(x, toPosition, (*env)->GetIntField(env, pos, j->x));
  CONVERT(y, toPosition, (*env)->GetIntField(env, pos, j->y));
  CONVERT(width, toSize, width);
  CONVERT(height, toSize, height);
  CONVERT(pixelWidth, toPixels, width);
  CONVERT(pixelHeight, toPixels, height);
#undef CONVERT
  if (bounds->width < 1)
    bounds->width = 1;
  if (bounds->height < 1)
    bounds->height = 1;
  if (bounds->pixelWidth < 1)
    bounds->pixelWidth = 1;
  if (bounds->pixelHeight < 1)
    bounds->pixelHeight = 1;
  return peer;
}

// Requires the AWT lock.
static struct wl_surface *createChild(JNIEnv *env, JBR *j, jobject parent,
                                      WindowSurface *win) {
  win->parent = (*env)->NewGlobalRef(env, parent);
  if (!win->parent) {
    return NULL;
  }

  jobject child = (*env)->NewObject(env, j->subsurface, j->newChild, parent,
                                    win->bounds.x, win->bounds.y);
  if ((*env)->ExceptionCheck(env) || !child) {
    return NULL;
  }

  win->child = (*env)->NewGlobalRef(env, child);
  if (!win->child) {
    jthrowable error = takeException(env);
    (*env)->CallVoidMethod(env, child, j->dispose);
    restoreException(env, error);
    return NULL;
  }

  win->subsurface = (struct wl_subsurface *)(*env)->GetLongField(
      env, child, j->subsurfacePtr);
  struct wl_surface *above =
      (struct wl_surface *)(*env)->CallLongMethod(env, parent, j->getPointer);
  if ((*env)->ExceptionCheck(env) || !above || !win->subsurface) {
    return NULL;
  }

  struct wl_surface *surface =
      (struct wl_surface *)(*env)->CallLongMethod(env, child, j->getPointer);
  if ((*env)->ExceptionCheck(env) || !surface) {
    return NULL;
  }

  // JBR puts subsurfaces below the window for shadows.
  wl_subsurface_place_above(win->subsurface, above);
  // Let the canvas update independently of Swing.
  wl_subsurface_set_desync(win->subsurface);
  (*env)->CallVoidMethod(env, child, j->setSize, win->bounds.width,
                         win->bounds.height);
  if ((*env)->ExceptionCheck(env)) {
    return NULL;
  }

  (*env)->CallVoidMethod(env, parent, j->commit);
  return surface;
}

static void updateChild(JNIEnv *env, JBR *j, WindowSurface *win,
                        const WindowBounds *bounds) {
  if (bounds->width != win->bounds.width ||
      bounds->height != win->bounds.height) {
    (*env)->CallVoidMethod(env, win->child, j->setSize, bounds->width,
                           bounds->height);
    if ((*env)->ExceptionCheck(env)) {
      return;
    }
  }

  if (bounds->x != win->bounds.x || bounds->y != win->bounds.y) {
    // The parent must commit position changes.
    wl_subsurface_set_position(win->subsurface, bounds->x, bounds->y);
    (*env)->CallVoidMethod(env, win->parent, j->commit);
  }
}

typedef enum { WINDOW_UNAVAILABLE, WINDOW_READY, WINDOW_CREATED } WindowState;

// The AWT lock protects JBR surfaces. Release it before blocking EGL calls.
static WindowState updateWindow(JNIEnv *env, AWTContext *ctx) {
  WaylandContext *wl = ctx->wayland;
  WindowSurface *win = &wl->window;
  JBR *j = &wl->jbr;
  WindowBounds bounds;
  jobject peer = getBounds(env, ctx, &bounds);
  if (!peer || !lockAWT(env, j)) {
    return WINDOW_UNAVAILABLE;
  }

  jobject parent = (*env)->CallObjectMethod(env, peer, j->getSurface);
  if ((*env)->ExceptionCheck(env) || !parent) {
    unlockAWT(env, j);
    return WINDOW_UNAVAILABLE;
  }

  if ((*env)->IsSameObject(env, win->parent, parent)) {
    updateChild(env, j, win, &bounds);
    if (!unlockAWT(env, j)) {
      return WINDOW_UNAVAILABLE;
    }

    if (bounds.pixelWidth != win->bounds.pixelWidth ||
        bounds.pixelHeight != win->bounds.pixelHeight) {
      wl_egl_window_resize(win->window, bounds.pixelWidth, bounds.pixelHeight,
                           0, 0);
    }

    win->bounds = bounds;
    return WINDOW_READY;
  }

  WindowSurface next = {.bounds = bounds};
  struct wl_surface *surface = createChild(env, j, parent, &next);
  if (!unlockAWT(env, j) || !surface) {
    rlawtThrow(env, "unable to create Wayland canvas");
    goto fail;
  }

  next.window =
      wl_egl_window_create(surface, bounds.pixelWidth, bounds.pixelHeight);
  if (!next.window) {
    rlawtThrow(env, "unable to allocate Wayland EGL window");
    goto fail;
  }

  next.surface = eglCreatePlatformWindowSurface(wl->display, wl->config,
                                                next.window, NULL);
  if (!next.surface) {
    eglError(env, "create Wayland EGL surface");
    goto fail;
  }

  if (!bindSurface(env, ctx, next.surface)) {
    goto fail;
  }

  if (win->surface) {
    if (!eglSwapInterval(wl->display, wl->interval)) {
      eglError(env, "restore EGL swap interval");
      if (bindSurface(env, ctx, win->surface)) {
        goto fail;
      }
      // The new surface is still current, so don't destroy it.
    }
    destroyWindow(env, wl, win);
  }

  *win = next;
  return WINDOW_CREATED;

fail:
  destroyWindow(env, wl, &next);
  return WINDOW_UNAVAILABLE;
}

static void destroyContext(JNIEnv *env, AWTContext *ctx) {
  WaylandContext *wl = ctx->wayland;
  if (!wl) {
    return;
  }

  if (ctx->context) {
    if (eglGetCurrentContext() == ctx->context) {
      bindSurface(env, ctx, EGL_NO_SURFACE);
    }
    eglDestroyContext(wl->display, ctx->context);
    ctx->context = EGL_NO_CONTEXT;
  }

  destroyWindow(env, wl, &wl->window);
  (*env)->DeleteGlobalRef(env, wl->jbr.toolkit);
  (*env)->DeleteGlobalRef(env, wl->jbr.peer);
  (*env)->DeleteGlobalRef(env, wl->jbr.subsurface);
  // Don't terminate the shared EGL display.
  free(wl);
  ctx->wayland = NULL;
}

void rlawtContextFreePlatform(JNIEnv *env, AWTContext *ctx) {
  destroyContext(env, ctx);
  (*env)->DeleteGlobalRef(env, ctx->component);
}

JNIEXPORT jlong JNICALL Java_net_runelite_rlawt_AWTContext_create0(
    JNIEnv *env, jclass _self, jobject component) {
  AWTContext *ctx = calloc(1, sizeof(*ctx));
  if (!ctx) {
    rlawtThrow(env, "cannot allocate AWT context");
    return 0;
  }

  // Keep the component so we can track changes to its window.
  ctx->component = (*env)->NewGlobalRef(env, component);
  if (!ctx->component) {
    free(ctx);
    rlawtThrow(env, "cannot retain Wayland component");
    return 0;
  }

  return (jlong)ctx;
}

JNIEXPORT void JNICALL
Java_net_runelite_rlawt_AWTContext_createGLContext(JNIEnv *env, jobject self) {
  AWTContext *ctx = rlawtGetContext(env, self);
  if (!ctx || !rlawtContextState(env, ctx, false)) {
    return;
  }

  ctx->wayland = calloc(1, sizeof(*ctx->wayland));
  if (!ctx->wayland) {
    rlawtThrow(env, "unable to allocate Wayland context");
    return;
  }
  if (!initJBR(env, ctx->wayland)) {
    rlawtThrow(env, "incompatible JBR Wayland toolkit");
  } else if (initEGL(env, ctx)) {
    if (updateWindow(env, ctx) == WINDOW_CREATED) {
      ctx->contextCreated = true;
      return;
    }
    rlawtThrow(env, "Wayland window has no surface");
  }
  destroyContext(env, ctx);
}

static AWTContext *getCurrentContext(JNIEnv *env, jobject self) {
  AWTContext *ctx = rlawtGetContext(env, self);
  if (!ctx || !rlawtContextState(env, ctx, true)) {
    return NULL;
  }
  if (eglGetCurrentContext() != ctx->context) {
    rlawtThrow(env, "Wayland context must be current");
    return NULL;
  }
  return ctx;
}

JNIEXPORT jint JNICALL Java_net_runelite_rlawt_AWTContext_setSwapInterval(
    JNIEnv *env, jobject self, jint interval) {
  AWTContext *ctx = getCurrentContext(env, self);
  if (!ctx) {
    return 0;
  }

  WaylandContext *wl = ctx->wayland;
  EGLint min, max;
  if (!eglGetConfigAttrib(wl->display, wl->config, EGL_MIN_SWAP_INTERVAL,
                          &min) ||
      !eglGetConfigAttrib(wl->display, wl->config, EGL_MAX_SWAP_INTERVAL,
                          &max)) {
    eglError(env, "query EGL swap interval limits");
    return 0;
  }

  // TODO support adaptive sync
  interval = interval == INT_MIN ? INT_MAX : abs(interval);
  // Match EGL's limits so we return the actual interval.
  if (interval < min)
    interval = min;
  if (interval > max)
    interval = max;
  if (!eglSwapInterval(wl->display, interval)) {
    eglError(env, "set EGL swap interval");
    return 0;
  }

  wl->interval = interval;
  return interval;
}

JNIEXPORT void JNICALL
Java_net_runelite_rlawt_AWTContext_makeCurrent(JNIEnv *env, jobject self) {
  AWTContext *ctx = rlawtGetContext(env, self);
  if (ctx && rlawtContextState(env, ctx, true)) {
    bindSurface(env, ctx, ctx->wayland->window.surface);
  }
}

JNIEXPORT void JNICALL
Java_net_runelite_rlawt_AWTContext_detachCurrent(JNIEnv *env, jobject self) {
  AWTContext *ctx = rlawtGetContext(env, self);
  if (ctx && rlawtContextState(env, ctx, true)) {
    bindSurface(env, ctx, EGL_NO_SURFACE);
  }
}

JNIEXPORT void JNICALL
Java_net_runelite_rlawt_AWTContext_swapBuffers(JNIEnv *env, jobject self) {
  AWTContext *ctx = getCurrentContext(env, self);
  // Only swap if we still have the surface we drew to.
  if (!ctx || updateWindow(env, ctx) != WINDOW_READY) {
    return;
  }

  WaylandContext *wl = ctx->wayland;
  if (!eglSwapBuffers(wl->display, wl->window.surface)) {
    eglError(env, "swap Wayland EGL buffers");
  }
}
