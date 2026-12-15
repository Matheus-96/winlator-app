// xrbridge: sessao OpenXR imersiva dentro da XServerDisplayActivity (CoC Standalone, fase Q2).
// - Laco OpenXR numa thread propria, com contexto EGL/GLES3 proprio.
// - Cada olho recebe metade da imagem da janela do Wine (AHardwareBuffer que o Vortek preenche).
// - Servidor TCP em 127.0.0.1:Q2_PORT entrega a pose da cabeca a DLL x86 no Wine.
#include <jni.h>
#include <android/log.h>
#include <android/hardware_buffer.h>

#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <time.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "q2proto.h"

#define TAG "CocXR"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace {

JavaVM* g_vm = nullptr;
jobject g_activity = nullptr;
std::atomic<bool> g_quit{false};
std::thread g_xrThread, g_poseThread;

std::mutex g_poseMutex;
Q2Pose g_pose{};

std::mutex g_bufMutex;
AHardwareBuffer* g_pendingBuf = nullptr;  // adquirido; a thread do XR assume a posse
bool g_bufChanged = false;
int g_bufW = 0, g_bufH = 0;

double NowSec() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

#define XR_CHECK(call)                                                   \
    do {                                                                 \
        XrResult r_ = (call);                                            \
        if (XR_FAILED(r_)) {                                             \
            LOGE("%s falhou: %d (linha %d)", #call, (int)r_, __LINE__);  \
            return false;                                                \
        }                                                                \
    } while (0)

void CopyPose(float* dst, const XrPosef& p) {
    dst[0] = p.position.x; dst[1] = p.position.y; dst[2] = p.position.z;
    dst[3] = p.orientation.x; dst[4] = p.orientation.y; dst[5] = p.orientation.z; dst[6] = p.orientation.w;
}

// ---------------------------------------------------------------- GL
const char* kVS =
    "#version 300 es\n"
    "out vec2 vUv;\n"
    "uniform vec2 uOffScale;\n"  // x = deslocamento em u, y = escala em u
    "void main(){\n"
    "  vec2 p = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);\n"
    "  vec2 t = p * 0.5 + 0.5;\n"
    "  vUv = vec2(uOffScale.x + t.x * uOffScale.y, 1.0 - t.y);\n"  // linha 0 do AHB = topo
    "  gl_Position = vec4(p, 0.0, 1.0);\n"
    "}\n";
const char* kFS =
    "#version 300 es\n"
    "precision mediump float;\n"
    "in vec2 vUv;\n"
    "uniform sampler2D uTex;\n"
    "out vec4 oColor;\n"
    "void main(){ oColor = vec4(texture(uTex, vUv).rgb, 1.0); }\n";

GLuint CompileShader(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        LOGE("shader: %s", log);
    }
    return s;
}

struct Eye {
    XrSwapchain swapchain = XR_NULL_HANDLE;
    int32_t w = 0, h = 0;
    std::vector<XrSwapchainImageOpenGLESKHR> images;
    std::vector<GLuint> fbos;
};

struct Xr {
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace local = XR_NULL_HANDLE, view = XR_NULL_HANDLE;
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    bool running = false;
    Eye eyes[2];

    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLConfig cfg = nullptr;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
    GLuint prog = 0, vao = 0;
    GLint uOffScale = -1;

    AHardwareBuffer* buf = nullptr;
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    GLuint tex = 0;
};

bool InitEgl(Xr& x) {
    x.dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(x.dpy, nullptr, nullptr)) { LOGE("eglInitialize"); return false; }
    const EGLint cfgAttr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                              EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(x.dpy, cfgAttr, &x.cfg, 1, &n) || n < 1) { LOGE("eglChooseConfig"); return false; }
    const EGLint ctxAttr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    x.ctx = eglCreateContext(x.dpy, x.cfg, EGL_NO_CONTEXT, ctxAttr);
    if (x.ctx == EGL_NO_CONTEXT) { LOGE("eglCreateContext"); return false; }
    const EGLint pbAttr[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    x.surf = eglCreatePbufferSurface(x.dpy, x.cfg, pbAttr);
    if (!eglMakeCurrent(x.dpy, x.surf, x.surf, x.ctx)) { LOGE("eglMakeCurrent"); return false; }

    x.prog = glCreateProgram();
    glAttachShader(x.prog, CompileShader(GL_VERTEX_SHADER, kVS));
    glAttachShader(x.prog, CompileShader(GL_FRAGMENT_SHADER, kFS));
    glLinkProgram(x.prog);
    x.uOffScale = glGetUniformLocation(x.prog, "uOffScale");
    glGenVertexArrays(1, &x.vao);
    LOGI("EGL ok: %s", (const char*)glGetString(GL_RENDERER));
    return true;
}

void DropImage(Xr& x) {
    if (x.tex) { glDeleteTextures(1, &x.tex); x.tex = 0; }
    if (x.image != EGL_NO_IMAGE_KHR) { eglDestroyImageKHR(x.dpy, x.image); x.image = EGL_NO_IMAGE_KHR; }
    if (x.buf) { AHardwareBuffer_release(x.buf); x.buf = nullptr; }
}

void TakePendingBuffer(Xr& x) {
    AHardwareBuffer* nb = nullptr;
    int w = 0, h = 0;
    {
        std::lock_guard<std::mutex> lk(g_bufMutex);
        if (!g_bufChanged) return;
        g_bufChanged = false;
        nb = g_pendingBuf;
        g_pendingBuf = nullptr;
        w = g_bufW; h = g_bufH;
    }
    DropImage(x);
    if (!nb) { LOGI("janela: nenhuma"); return; }
    x.buf = nb;
    const EGLint attr[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    EGLClientBuffer cb = eglGetNativeClientBufferANDROID(nb);
    x.image = cb ? eglCreateImageKHR(x.dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, cb, attr) : EGL_NO_IMAGE_KHR;
    if (x.image == EGL_NO_IMAGE_KHR) { LOGE("eglCreateImageKHR falhou"); DropImage(x); return; }
    glGenTextures(1, &x.tex);
    glBindTexture(GL_TEXTURE_2D, x.tex);
    glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, (GLeglImageOES)x.image);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    LOGI("janela: AHB %dx%d importado", w, h);
}

// ---------------------------------------------------------------- XR
bool InitXr(Xr& x, JNIEnv* env) {
    PFN_xrInitializeLoaderKHR initLoader = nullptr;
    xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", (PFN_xrVoidFunction*)&initLoader);
    if (initLoader) {
        XrLoaderInitInfoAndroidKHR li{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
        li.applicationVM = g_vm;
        li.applicationContext = g_activity;
        XR_CHECK(initLoader((XrLoaderInitInfoBaseHeaderKHR*)&li));
    }

    const char* exts[] = {XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME, XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME};
    XrInstanceCreateInfoAndroidKHR ai{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    ai.applicationVM = g_vm;
    ai.applicationActivity = g_activity;
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    ci.next = &ai;
    strcpy(ci.applicationInfo.applicationName, "CocVR Standalone");
    ci.applicationInfo.applicationVersion = 1;
    strcpy(ci.applicationInfo.engineName, "Winlator");
    ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    ci.enabledExtensionCount = 2;
    ci.enabledExtensionNames = exts;
    XR_CHECK(xrCreateInstance(&ci, &x.instance));

    XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
    xrGetInstanceProperties(x.instance, &ip);
    LOGI("runtime: %s %u.%u.%u", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion),
         XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion));

    XrSystemGetInfo si{XR_TYPE_SYSTEM_GET_INFO};
    si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XR_CHECK(xrGetSystem(x.instance, &si, &x.system));

    PFN_xrGetOpenGLESGraphicsRequirementsKHR getReq = nullptr;
    XR_CHECK(xrGetInstanceProcAddr(x.instance, "xrGetOpenGLESGraphicsRequirementsKHR", (PFN_xrVoidFunction*)&getReq));
    XrGraphicsRequirementsOpenGLESKHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
    XR_CHECK(getReq(x.instance, x.system, &req));

    if (!InitEgl(x)) return false;

    XrGraphicsBindingOpenGLESAndroidKHR gb{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
    gb.display = x.dpy;
    gb.config = x.cfg;
    gb.context = x.ctx;
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &gb;
    sci.systemId = x.system;
    XR_CHECK(xrCreateSession(x.instance, &sci, &x.session));

    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.poseInReferenceSpace.orientation.w = 1.0f;
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    XR_CHECK(xrCreateReferenceSpace(x.session, &rs, &x.local));
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    XR_CHECK(xrCreateReferenceSpace(x.session, &rs, &x.view));

    uint32_t nv = 0;
    XR_CHECK(xrEnumerateViewConfigurationViews(x.instance, x.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &nv, nullptr));
    std::vector<XrViewConfigurationView> vcv(nv, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    XR_CHECK(xrEnumerateViewConfigurationViews(x.instance, x.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, nv, &nv, vcv.data()));
    if (nv != 2) { LOGE("views = %u", nv); return false; }

    uint32_t nf = 0;
    XR_CHECK(xrEnumerateSwapchainFormats(x.session, 0, &nf, nullptr));
    std::vector<int64_t> fmts(nf);
    XR_CHECK(xrEnumerateSwapchainFormats(x.session, nf, &nf, fmts.data()));
    int64_t fmt = fmts.empty() ? GL_RGBA8 : fmts[0];
    for (int64_t f : fmts) if (f == GL_RGBA8) fmt = GL_RGBA8;  // a imagem do jogo ja vem em gama: sem sRGB
    LOGI("formato do swapchain: 0x%llx", (long long)fmt);

    for (int e = 0; e < 2; e++) {
        Eye& eye = x.eyes[e];
        eye.w = (int32_t)vcv[e].recommendedImageRectWidth;
        eye.h = (int32_t)vcv[e].recommendedImageRectHeight;
        XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        sc.format = fmt;
        sc.sampleCount = 1;
        sc.width = eye.w;
        sc.height = eye.h;
        sc.faceCount = 1;
        sc.arraySize = 1;
        sc.mipCount = 1;
        XR_CHECK(xrCreateSwapchain(x.session, &sc, &eye.swapchain));
        uint32_t ni = 0;
        XR_CHECK(xrEnumerateSwapchainImages(eye.swapchain, 0, &ni, nullptr));
        eye.images.assign(ni, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
        XR_CHECK(xrEnumerateSwapchainImages(eye.swapchain, ni, &ni, (XrSwapchainImageBaseHeader*)eye.images.data()));
        eye.fbos.resize(ni);
        glGenFramebuffers((GLsizei)ni, eye.fbos.data());
        for (uint32_t i = 0; i < ni; i++) {
            glBindFramebuffer(GL_FRAMEBUFFER, eye.fbos[i]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, eye.images[i].image, 0);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        LOGI("olho %d: %dx%d, %u imagens", e, eye.w, eye.h, ni);
    }
    return true;
}

void HandleEvents(Xr& x) {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(x.instance, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            auto* sc = (XrEventDataSessionStateChanged*)&ev;
            x.state = sc->state;
            LOGI("estado da sessao: %d", (int)x.state);
            if (x.state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                if (XR_SUCCEEDED(xrBeginSession(x.session, &bi))) x.running = true;
            } else if (x.state == XR_SESSION_STATE_STOPPING) {
                xrEndSession(x.session);
                x.running = false;
            } else if (x.state == XR_SESSION_STATE_EXITING || x.state == XR_SESSION_STATE_LOSS_PENDING) {
                x.running = false;
                g_quit = true;
            }
        } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            g_quit = true;
        }
        ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

void RenderEye(Xr& x, int e, GLuint fbo) {
    const Eye& eye = x.eyes[e];
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, eye.w, eye.h);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    if (x.tex) {
        glUseProgram(x.prog);
        glUniform2f(x.uOffScale, e == 0 ? 0.0f : 0.5f, 0.5f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, x.tex);
        glBindVertexArray(x.vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(0);
        glBindTexture(GL_TEXTURE_2D, 0);
    } else {
        // Sem janela: verde escuro na esquerda, roxo escuro na direita.
        if (e == 0) glClearColor(0.05f, 0.25f, 0.05f, 1.0f);
        else glClearColor(0.25f, 0.05f, 0.25f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void Frame(Xr& x, uint32_t frameIndex) {
    XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    if (XR_FAILED(xrWaitFrame(x.session, &wi, &fs))) return;
    XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
    if (XR_FAILED(xrBeginFrame(x.session, &bi))) return;

    TakePendingBuffer(x);

    XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO};
    vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    vli.displayTime = fs.predictedDisplayTime;
    vli.space = x.local;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t nv = 0;
    xrLocateViews(x.session, &vli, &vs, 2, &nv, views);

    XrSpaceLocation hl{XR_TYPE_SPACE_LOCATION};
    xrLocateSpace(x.view, x.local, fs.predictedDisplayTime, &hl);
    bool headValid = (hl.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0;
    {
        std::lock_guard<std::mutex> lk(g_poseMutex);
        g_pose.magic = Q2_MAGIC;
        g_pose.frame = frameIndex;
        g_pose.displayTime = fs.predictedDisplayTime;
        CopyPose(g_pose.head, hl.pose);
        for (int e = 0; e < 2; e++) {
            CopyPose(g_pose.eye[e], views[e].pose);
            g_pose.fov[e][0] = views[e].fov.angleLeft;
            g_pose.fov[e][1] = views[e].fov.angleRight;
            g_pose.fov[e][2] = views[e].fov.angleUp;
            g_pose.fov[e][3] = views[e].fov.angleDown;
        }
        g_pose.sessionState = (uint32_t)x.state;
        g_pose.flags = (headValid ? 1u : 0u) | (x.tex ? 2u : 0u);
    }

    XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                               {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    const XrCompositionLayerBaseHeader* layers[1] = {(XrCompositionLayerBaseHeader*)&layer};
    uint32_t layerCount = 0;

    if (fs.shouldRender && nv == 2 && (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {
        for (int e = 0; e < 2; e++) {
            Eye& eye = x.eyes[e];
            uint32_t idx = 0;
            XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            xrAcquireSwapchainImage(eye.swapchain, &ai, &idx);
            XrSwapchainImageWaitInfo wsi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            wsi.timeout = XR_INFINITE_DURATION;
            xrWaitSwapchainImage(eye.swapchain, &wsi);
            RenderEye(x, e, eye.fbos[idx]);
            XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            xrReleaseSwapchainImage(eye.swapchain, &ri);

            pv[e].pose = views[e].pose;
            pv[e].fov = views[e].fov;
            pv[e].subImage.swapchain = eye.swapchain;
            pv[e].subImage.imageRect.offset = {0, 0};
            pv[e].subImage.imageRect.extent = {eye.w, eye.h};
        }
        layer.space = x.local;
        layer.viewCount = 2;
        layer.views = pv;
        layerCount = 1;
    }

    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = layerCount;
    ei.layers = layers;
    xrEndFrame(x.session, &ei);
}

void Shutdown(Xr& x) {
    if (x.dpy != EGL_NO_DISPLAY && x.ctx != EGL_NO_CONTEXT) DropImage(x);
    for (Eye& eye : x.eyes) {
        if (!eye.fbos.empty()) glDeleteFramebuffers((GLsizei)eye.fbos.size(), eye.fbos.data());
        if (eye.swapchain) xrDestroySwapchain(eye.swapchain);
    }
    if (x.view) xrDestroySpace(x.view);
    if (x.local) xrDestroySpace(x.local);
    if (x.session) xrDestroySession(x.session);
    if (x.instance) xrDestroyInstance(x.instance);
    if (x.dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(x.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (x.surf != EGL_NO_SURFACE) eglDestroySurface(x.dpy, x.surf);
        if (x.ctx != EGL_NO_CONTEXT) eglDestroyContext(x.dpy, x.ctx);
    }
    LOGI("XR encerrado");
}

void XrThread() {
    JNIEnv* env = nullptr;
    g_vm->AttachCurrentThread(&env, nullptr);
    Xr x;
    if (InitXr(x, env)) {
        LOGI("XR pronto");
        uint32_t frame = 0, framesInSec = 0;
        double last = NowSec();
        while (!g_quit) {
            HandleEvents(x);
            if (!x.running) { usleep(50000); continue; }
            Frame(x, ++frame);
            framesInSec++;
            double now = NowSec();
            if (now - last >= 1.0) {
                Q2Pose p;
                { std::lock_guard<std::mutex> lk(g_poseMutex); p = g_pose; }
                LOGI("fps %.1f | cabeca pos %.3f %.3f %.3f quat %.3f %.3f %.3f %.3f | flags %u",
                     framesInSec / (now - last), p.head[0], p.head[1], p.head[2], p.head[3], p.head[4], p.head[5],
                     p.head[6], p.flags);
                framesInSec = 0;
                last = now;
            }
        }
    }
    Shutdown(x);
    g_vm->DetachCurrentThread();
}

// ---------------------------------------------------------------- pose por TCP
void ClientThread(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    LOGI("ponte: cliente conectado (fd %d)", fd);
    uint32_t served = 0;
    while (!g_quit) {
        pollfd pfd{fd, POLLIN, 0};
        int pr = poll(&pfd, 1, 500);
        if (pr == 0) continue;
        if (pr < 0) break;
        char c;
        if (recv(fd, &c, 1, 0) != 1) break;
        if (c != Q2_REQ_POSE) continue;
        Q2Pose p;
        { std::lock_guard<std::mutex> lk(g_poseMutex); p = g_pose; }
        p.magic = Q2_MAGIC;
        if (send(fd, &p, sizeof(p), MSG_NOSIGNAL) != (ssize_t)sizeof(p)) break;
        if ((++served % 300) == 1) LOGI("ponte: pose enviada #%u (quadro %u)", served, p.frame);
    }
    close(fd);
    LOGI("ponte: cliente saiu (%u poses)", served);
}

void PoseServerThread() {
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(Q2_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (sockaddr*)&a, sizeof(a)) != 0 || listen(ls, 4) != 0) {
        LOGE("ponte: bind/listen na porta %d falhou", Q2_PORT);
        close(ls);
        return;
    }
    LOGI("ponte: ouvindo 127.0.0.1:%d", Q2_PORT);
    while (!g_quit) {
        pollfd pfd{ls, POLLIN, 0};
        if (poll(&pfd, 1, 500) <= 0) continue;
        int fd = accept(ls, nullptr, nullptr);
        if (fd >= 0) std::thread(ClientThread, fd).detach();
    }
    close(ls);
}

}  // namespace

extern "C" JNIEXPORT void JNICALL Java_com_winlator_xr_XrBridge_nativeStart(JNIEnv* env, jclass, jobject activity) {
    if (g_xrThread.joinable()) return;
    env->GetJavaVM(&g_vm);
    g_activity = env->NewGlobalRef(activity);
    g_quit = false;
    g_xrThread = std::thread(XrThread);
    g_poseThread = std::thread(PoseServerThread);
}

extern "C" JNIEXPORT void JNICALL Java_com_winlator_xr_XrBridge_nativeStop(JNIEnv* env, jclass) {
    g_quit = true;
    if (g_xrThread.joinable()) g_xrThread.join();
    if (g_poseThread.joinable()) g_poseThread.join();
    if (g_activity) { env->DeleteGlobalRef(g_activity); g_activity = nullptr; }
    std::lock_guard<std::mutex> lk(g_bufMutex);
    if (g_pendingBuf) { AHardwareBuffer_release(g_pendingBuf); g_pendingBuf = nullptr; }
}

// Chamado pelo Java com o lock do X server: adquire o buffer na hora (0 = nenhuma janela).
extern "C" JNIEXPORT void JNICALL Java_com_winlator_xr_XrBridge_nativeSetWindowBuffer(JNIEnv*, jclass, jlong ptr,
                                                                                    jint w, jint h) {
    auto* nb = (AHardwareBuffer*)ptr;
    if (nb) AHardwareBuffer_acquire(nb);
    std::lock_guard<std::mutex> lk(g_bufMutex);
    if (g_pendingBuf) AHardwareBuffer_release(g_pendingBuf);
    g_pendingBuf = nb;
    g_bufW = w;
    g_bufH = h;
    g_bufChanged = true;
}
