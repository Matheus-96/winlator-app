// xrbridge: sessao OpenXR imersiva dentro da XServerDisplayActivity (CoC Standalone, fases Q2/Q3).
// - Laco OpenXR numa thread propria, com contexto EGL/GLES3 proprio.
// - A imagem vem da janela do Wine (AHardwareBuffer que o Vortek preenche).
// - Q3: o mod grava na ultima linha da janela o seq do quadro e manda por TCP a pose com que cada olho foi desenhado;
//   a camada de projecao usa essa pose e o FOV simetrico do mod (o compositor reprojeta). Sem dados do mod: modo da Q2.
// - Servidor TCP em 127.0.0.1:Q3_PORT: estado (cabeca, olhos, controles), quadros e vibracao.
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
#include <sys/system_properties.h>
#include <unistd.h>
#include <time.h>

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "q3proto.h"

#define TAG "CocXR"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace {

JavaVM* g_vm = nullptr;
jobject g_activity = nullptr;
std::atomic<bool> g_quit{false};
std::thread g_xrThread, g_poseThread;

std::mutex g_stateMutex;
Q3State g_state{};

// Quadros anunciados pelo mod, indexados por seq
const int kRing = 64;
std::mutex g_frameMutex;
Q3Frame g_frames[kRing];

std::mutex g_hapticMutex;
Q3Haptic g_haptic[2] = {};   // pedido pendente por mao (amplitude 0 = nenhum)
// Q6: legenda 3D recebida do mod (a imagem so chega quando o texto muda; a transparencia chega a cada passo do fade)
std::mutex g_subMutex;
Q3Sub g_subHdr{};
std::vector<unsigned char> g_subImg;   // ultima imagem RGBA recebida (linhas de cima para baixo)
bool g_subImgNew = false;
const double kCycleStep = 45.0;   // rodada 20: duracao de cada passo do ciclo de clock (s)
void Buzz(float amp, float sec);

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
XrPosef ToPose(const float* s) {
    XrPosef p;
    p.position = {s[0], s[1], s[2]};
    p.orientation = {s[3], s[4], s[5], s[6]};
    return p;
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
// A imagem do jogo ja vem em gama. Com swapchain sRGB o GLES codifica na escrita: linearizar antes (uLinear = 1).
// As ultimas linhas (faixa do quadro) saem pretas.
const char* kFS =
    "#version 300 es\n"
    "precision highp float;\n"
    "in vec2 vUv;\n"
    "uniform sampler2D uTex;\n"
    "uniform float uMaskV;\n"
    "uniform float uMaskT;\n"   // Qp-A2: faixas tambem no topo
    "uniform int uLinear;\n"
    "out vec4 oColor;\n"
    "void main(){\n"
    "  vec3 c = texture(uTex, vUv).rgb;\n"
    "  if (vUv.y > uMaskV || vUv.y < uMaskT) c = vec3(0.0);\n"
    "  if (uLinear == 1) c = mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c));\n"
    "  oColor = vec4(c, 1.0);\n"
    "}\n";
// Le as celulas da faixa: um pixel de saida por celula
const char* kStripFS =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform highp sampler2D uTex;\n"
    "uniform int uRow;\n"
    "uniform int uCell;\n"
    "uniform int uX0;\n"   // Qp-A2: coluna inicial da faixa (cantos da direita)
    "out vec4 oColor;\n"
    "void main(){ oColor = texelFetch(uTex, ivec2(uX0 + int(gl_FragCoord.x) * uCell + uCell / 2, uRow), 0); }\n";
// Qp-A2: copia exata (linha a linha) da janela para a textura propria do app
const char* kCopyFS =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform highp sampler2D uTex;\n"
    "out vec4 oColor;\n"
    "void main(){ oColor = texelFetch(uTex, ivec2(gl_FragCoord.xy), 0); }\n";
// Q4: vinheta de conforto (igual a do PC): preto pre-multiplicado, alfa radial de kVigClear a kVigEdge da meia-largura
const int kVigN = 512;
const float kVigHalf = 2.0f, kVigClear = 0.29f, kVigEdge = 0.44f;
const char* kVigFS =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform vec3 uVig;\n"  // x = clear, y = edge, z = tamanho da textura
    "out vec4 oColor;\n"
    "void main(){ vec2 p = gl_FragCoord.xy / uVig.z * 2.0 - 1.0; oColor = vec4(0.0, 0.0, 0.0, smoothstep(uVig.x, uVig.y, length(p))); }\n";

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
GLuint Link(const char* vs, const char* fs) {
    GLuint p = glCreateProgram();
    glAttachShader(p, CompileShader(GL_VERTEX_SHADER, vs));
    glAttachShader(p, CompileShader(GL_FRAGMENT_SHADER, fs));
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(p, sizeof(log), nullptr, log);
        LOGE("link: %s", log);
    }
    return p;
}

struct Sc {
    XrSwapchain swapchain = XR_NULL_HANDLE;
    int32_t w = 0, h = 0;
    std::vector<XrSwapchainImageOpenGLESKHR> images;
    std::vector<GLuint> fbos;
};

// Botoes na mesma ordem de vr::Btn do mod
const char* kBtnName[Q3_BTN_COUNT] = {"btn_a", "btn_b", "btn_x", "btn_y", "btn_menu", "btn_lstick", "btn_rstick",
                                      "btn_ltrig", "btn_rtrig", "btn_lgrip", "btn_rgrip"};
const char* kBtnPath[Q3_BTN_COUNT] = {
    "/user/hand/right/input/a/click", "/user/hand/right/input/b/click", "/user/hand/left/input/x/click",
    "/user/hand/left/input/y/click", "/user/hand/left/input/menu/click", "/user/hand/left/input/thumbstick/click",
    "/user/hand/right/input/thumbstick/click", "/user/hand/left/input/trigger/value",
    "/user/hand/right/input/trigger/value", "/user/hand/left/input/squeeze/value",
    "/user/hand/right/input/squeeze/value"};

struct Xr {
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace local = XR_NULL_HANDLE, view = XR_NULL_HANDLE;
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    bool running = false;
    Sc eyes[2], panel;
    int64_t format = 0;
    bool linear = false;

    // controles
    bool actionsOk = false;
    XrActionSet aset = XR_NULL_HANDLE;
    XrAction move = XR_NULL_HANDLE, turn = XR_NULL_HANDLE, btn[Q3_BTN_COUNT] = {}, val[2][2] = {}, haptic[2] = {};
    XrAction pose[2][2] = {};          // Q4: [mao][0 = grip, 1 = aim]
    XrSpace poseSpace[2][2] = {};
    uint32_t presses[Q3_BTN_COUNT] = {};
    int handLog[2] = {-1, -1};

    // rodada 20: niveis de CPU/GPU (XR_EXT_performance_settings), trocados por "adb shell setprop debug.cocxr.perf N"
    bool perfExt = false;
    PFN_xrPerfSettingsSetPerformanceLevelEXT setPerf = nullptr;
    int perfLevel = -1;   // -1 = nunca pedido (padrao do sistema)
    double perfT = 0;
    double cycleStart = 0;   // ciclo automatico (clique dos dois analogicos): base 45 s, depois niveis 1, 2, 3 a cada 45 s
    int cycleShown = 0;
    bool cycleOk = false;

    // legenda 3D (Q6)
    Sc sub;
    bool subFailed = false, subUpload = false, subShown = false, subFollowing = false;
    float subYaw = 0;
    double subT = 0;
    unsigned subDone = 0;
    std::vector<unsigned char> subFull, subTmp;
    int subW = 0, subH = 0;

    // vinheta (Q4)
    Sc vig;
    bool vigReady = false, vigFailed = false;
    float vigCur = 0;
    double vigT = 0;

    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLConfig cfg = nullptr;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
    GLuint prog = 0, vao = 0, stripProg = 0, stripTex = 0, stripFbo = 0;
    GLint uOffScale = -1, uMaskV = -1, uMaskT = -1, uLinear = -1, uRow = -1, uCell = -1, uX0 = -1, uVig = -1;
    GLuint vigProg = 0, copyProg = 0;

    // Qp-A2: o Vortek reescreve o AHB da janela sem sincronizar com o app (e avisa antes de a GPU terminar). Com debug.cocxr.sync
    // diferente de 0 (padrao), o app so aceita um quadro com a faixa igual nos quatro cantos, copia-o para snapTex, confere a
    // faixa na copia e so entao redesenha os olhos a partir dela; nos quadros do headset sem quadro novo, reenvia as imagens anteriores.
    bool sync = true;
    GLuint snapTex = 0, snapFbo = 0;
    int snapW = 0, snapH = 0;
    uint32_t shownSeq = 0, tornLive = 0, tornCopy = 0, fresh = 0, noTop = 0;
    bool eyesDrawn = false, panelDrawn = false;

    AHardwareBuffer* buf = nullptr;
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    GLuint tex = 0;
    int texW = 0, texH = 0, winW = 0, winH = 0;   // AHB e janela (devem coincidir)

    // quadro em exibicao
    Q3Frame frame{};
    bool haveFrame = false;
    uint32_t decodeFails = 0, missing = 0, decoded = 0;
};

XrPath P(Xr& x, const char* s) {
    XrPath p = XR_NULL_PATH;
    xrStringToPath(x.instance, s, &p);
    return p;
}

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

    x.prog = Link(kVS, kFS);
    x.uOffScale = glGetUniformLocation(x.prog, "uOffScale");
    x.uMaskV = glGetUniformLocation(x.prog, "uMaskV");
    x.uMaskT = glGetUniformLocation(x.prog, "uMaskT");
    x.copyProg = Link(kVS, kCopyFS);
    x.uLinear = glGetUniformLocation(x.prog, "uLinear");
    x.stripProg = Link(kVS, kStripFS);
    x.uRow = glGetUniformLocation(x.stripProg, "uRow");
    x.uCell = glGetUniformLocation(x.stripProg, "uCell");
    x.uX0 = glGetUniformLocation(x.stripProg, "uX0");
    x.vigProg = Link(kVS, kVigFS);
    x.uVig = glGetUniformLocation(x.vigProg, "uVig");
    glGenVertexArrays(1, &x.vao);

    glGenTextures(1, &x.stripTex);
    glBindTexture(GL_TEXTURE_2D, x.stripTex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, Q3_STRIP_BITS, 1);
    glBindTexture(GL_TEXTURE_2D, 0);
    glGenFramebuffers(1, &x.stripFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, x.stripFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, x.stripTex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) LOGE("FBO da faixa incompleto");
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    LOGI("EGL ok: %s", (const char*)glGetString(GL_RENDERER));
    return true;
}

void DropSnap(Xr& x) {
    if (x.snapFbo) { glDeleteFramebuffers(1, &x.snapFbo); x.snapFbo = 0; }
    if (x.snapTex) { glDeleteTextures(1, &x.snapTex); x.snapTex = 0; }
    x.snapW = x.snapH = 0;
    x.shownSeq = 0; x.eyesDrawn = x.panelDrawn = false;
}

void DropImage(Xr& x) {
    DropSnap(x);
    if (x.tex) { glDeleteTextures(1, &x.tex); x.tex = 0; }
    if (x.image != EGL_NO_IMAGE_KHR) { eglDestroyImageKHR(x.dpy, x.image); x.image = EGL_NO_IMAGE_KHR; }
    if (x.buf) { AHardwareBuffer_release(x.buf); x.buf = nullptr; }
    x.texW = x.texH = 0;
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
    AHardwareBuffer_Desc d{};
    AHardwareBuffer_describe(nb, &d);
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
    x.texW = (int)d.width; x.texH = (int)d.height; x.winW = w; x.winH = h;
    LOGI("janela: AHB %dx%d (janela %dx%d, formato %u) importado", x.texW, x.texH, w, h, d.format);
}

// ---------------------------------------------------------------- XR
bool MakeSwapchain(Xr& x, Sc& sc, int32_t w, int32_t h, const char* name) {
    sc.w = w; sc.h = h;
    XrSwapchainCreateInfo c{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    c.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    c.format = x.format;
    c.sampleCount = 1;
    c.width = w;
    c.height = h;
    c.faceCount = 1;
    c.arraySize = 1;
    c.mipCount = 1;
    XR_CHECK(xrCreateSwapchain(x.session, &c, &sc.swapchain));
    uint32_t ni = 0;
    XR_CHECK(xrEnumerateSwapchainImages(sc.swapchain, 0, &ni, nullptr));
    sc.images.assign(ni, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    XR_CHECK(xrEnumerateSwapchainImages(sc.swapchain, ni, &ni, (XrSwapchainImageBaseHeader*)sc.images.data()));
    sc.fbos.resize(ni);
    glGenFramebuffers((GLsizei)ni, sc.fbos.data());
    for (uint32_t i = 0; i < ni; i++) {
        glBindFramebuffer(GL_FRAMEBUFFER, sc.fbos[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, sc.images[i].image, 0);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    LOGI("swapchain %s: %dx%d, %u imagens", name, w, h, ni);
    return true;
}

bool InitActions(Xr& x) {
    XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy(si.actionSetName, "gameplay");
    strcpy(si.localizedActionSetName, "Gameplay");
    XR_CHECK(xrCreateActionSet(x.instance, &si, &x.aset));
    auto make = [&](const char* name, XrActionType t, XrAction* out) {
        XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
        strcpy(ci.actionName, name);
        strcpy(ci.localizedActionName, name);
        ci.actionType = t;
        return XR_SUCCEEDED(xrCreateAction(x.aset, &ci, out));
    };
    std::vector<XrActionSuggestedBinding> b;
    if (!make("move", XR_ACTION_TYPE_VECTOR2F_INPUT, &x.move) || !make("turn", XR_ACTION_TYPE_VECTOR2F_INPUT, &x.turn)) return false;
    b.push_back({x.move, P(x, "/user/hand/left/input/thumbstick")});
    b.push_back({x.turn, P(x, "/user/hand/right/input/thumbstick")});
    for (int i = 0; i < Q3_BTN_COUNT; i++) {
        if (!make(kBtnName[i], XR_ACTION_TYPE_BOOLEAN_INPUT, &x.btn[i])) return false;
        b.push_back({x.btn[i], P(x, kBtnPath[i])});
    }
    const char* vn[2][2] = {{"trigger_left", "squeeze_left"}, {"trigger_right", "squeeze_right"}};
    const char* vp[2][2] = {{"/user/hand/left/input/trigger/value", "/user/hand/left/input/squeeze/value"},
                            {"/user/hand/right/input/trigger/value", "/user/hand/right/input/squeeze/value"}};
    const char* hn[2] = {"haptic_left", "haptic_right"};
    const char* hp[2] = {"/user/hand/left/output/haptic", "/user/hand/right/output/haptic"};
    for (int h = 0; h < 2; h++) {
        for (int k = 0; k < 2; k++) {
            if (!make(vn[h][k], XR_ACTION_TYPE_FLOAT_INPUT, &x.val[h][k])) return false;
            b.push_back({x.val[h][k], P(x, vp[h][k])});
        }
        if (!make(hn[h], XR_ACTION_TYPE_VIBRATION_OUTPUT, &x.haptic[h])) return false;
        b.push_back({x.haptic[h], P(x, hp[h])});
    }
    // Q4: pose dos controles (grip = posicao, aim = orientacao, como o mod no PC)
    const char* pn[2][2] = {{"grip_left", "aim_left"}, {"grip_right", "aim_right"}};
    const char* pp[2][2] = {{"/user/hand/left/input/grip/pose", "/user/hand/left/input/aim/pose"},
                            {"/user/hand/right/input/grip/pose", "/user/hand/right/input/aim/pose"}};
    for (int h = 0; h < 2; h++)
        for (int k = 0; k < 2; k++) {
            if (!make(pn[h][k], XR_ACTION_TYPE_POSE_INPUT, &x.pose[h][k])) return false;
            b.push_back({x.pose[h][k], P(x, pp[h][k])});
        }
    XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    sb.interactionProfile = P(x, "/interaction_profiles/oculus/touch_controller");
    sb.countSuggestedBindings = (uint32_t)b.size();
    sb.suggestedBindings = b.data();
    XR_CHECK(xrSuggestInteractionProfileBindings(x.instance, &sb));
    XrSessionActionSetsAttachInfo ai{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    ai.countActionSets = 1;
    ai.actionSets = &x.aset;
    XR_CHECK(xrAttachSessionActionSets(x.session, &ai));
    for (int h = 0; h < 2; h++)
        for (int k = 0; k < 2; k++) {
            XrActionSpaceCreateInfo sc{XR_TYPE_ACTION_SPACE_CREATE_INFO};
            sc.action = x.pose[h][k];
            sc.poseInActionSpace.orientation.w = 1.0f;
            XR_CHECK(xrCreateActionSpace(x.session, &sc, &x.poseSpace[h][k]));
        }
    LOGI("acoes dos controles criadas (com pose das maos)");
    return true;
}

bool InitXr(Xr& x, JNIEnv* env) {
    PFN_xrInitializeLoaderKHR initLoader = nullptr;
    xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", (PFN_xrVoidFunction*)&initLoader);
    if (initLoader) {
        XrLoaderInitInfoAndroidKHR li{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
        li.applicationVM = g_vm;
        li.applicationContext = g_activity;
        XR_CHECK(initLoader((XrLoaderInitInfoBaseHeaderKHR*)&li));
    }

    const char* exts[3] = {XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME, XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME, nullptr};
    uint32_t nExt = 2;
    {
        uint32_t n = 0;
        xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr);
        std::vector<XrExtensionProperties> props(n, {XR_TYPE_EXTENSION_PROPERTIES});
        xrEnumerateInstanceExtensionProperties(nullptr, n, &n, props.data());
        for (auto& p : props)
            if (!strcmp(p.extensionName, XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME)) x.perfExt = true;
        if (x.perfExt) exts[nExt++] = XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME;
        LOGI("XR_EXT_performance_settings: %s", x.perfExt ? "disponivel" : "AUSENTE");
    }
    XrInstanceCreateInfoAndroidKHR ai{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    ai.applicationVM = g_vm;
    ai.applicationActivity = g_activity;
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    ci.next = &ai;
    strcpy(ci.applicationInfo.applicationName, "CocVR Standalone");
    ci.applicationInfo.applicationVersion = 1;
    strcpy(ci.applicationInfo.engineName, "Winlator");
    ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    ci.enabledExtensionCount = nExt;
    ci.enabledExtensionNames = exts;
    XR_CHECK(xrCreateInstance(&ci, &x.instance));
    if (x.perfExt) xrGetInstanceProcAddr(x.instance, "xrPerfSettingsSetPerformanceLevelEXT", (PFN_xrVoidFunction*)&x.setPerf);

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

    // A imagem do jogo vem em gama: swapchain sRGB + linearizar no shader (o compositor trata RGBA8 como linear)
    uint32_t nf = 0;
    XR_CHECK(xrEnumerateSwapchainFormats(x.session, 0, &nf, nullptr));
    std::vector<int64_t> fmts(nf);
    XR_CHECK(xrEnumerateSwapchainFormats(x.session, nf, &nf, fmts.data()));
    x.format = fmts.empty() ? GL_RGBA8 : fmts[0];
    for (int64_t f : fmts) if (f == GL_RGBA8) x.format = GL_RGBA8;
    for (int64_t f : fmts) if (f == GL_SRGB8_ALPHA8) x.format = GL_SRGB8_ALPHA8;
    x.linear = x.format == GL_SRGB8_ALPHA8;
    LOGI("formato do swapchain: 0x%llx (%s)", (long long)x.format, x.linear ? "sRGB, lineariza" : "sem sRGB");

    for (int e = 0; e < 2; e++)
        if (!MakeSwapchain(x, x.eyes[e], (int32_t)vcv[e].recommendedImageRectWidth, (int32_t)vcv[e].recommendedImageRectHeight, e ? "olho direito" : "olho esquerdo"))
            return false;
    x.actionsOk = InitActions(x);
    if (!x.actionsOk) LOGE("sem acoes: controles desligados");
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

// Le os controles e aplica as vibracoes pendentes. Preenche a parte de controles de st.
void SyncControls(Xr& x, Q3State& st) {
    if (!x.actionsOk) return;
    XrActiveActionSet as{x.aset, XR_NULL_PATH};
    XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
    si.countActiveActionSets = 1;
    si.activeActionSets = &as;
    const bool focused = xrSyncActions(x.session, &si) == XR_SUCCESS;
    if (focused) {
        st.flags |= 4u;
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
        XrActionStateVector2f v{XR_TYPE_ACTION_STATE_VECTOR2F};
        gi.action = x.move;
        if (XR_SUCCEEDED(xrGetActionStateVector2f(x.session, &gi, &v)) && v.isActive) { st.stick[0] = v.currentState.x; st.stick[1] = v.currentState.y; }
        v = {XR_TYPE_ACTION_STATE_VECTOR2F};
        gi.action = x.turn;
        if (XR_SUCCEEDED(xrGetActionStateVector2f(x.session, &gi, &v)) && v.isActive) { st.stick[2] = v.currentState.x; st.stick[3] = v.currentState.y; }
        for (int i = 0; i < Q3_BTN_COUNT; i++) {
            XrActionStateBoolean s{XR_TYPE_ACTION_STATE_BOOLEAN};
            gi.action = x.btn[i];
            if (XR_SUCCEEDED(xrGetActionStateBoolean(x.session, &gi, &s)) && s.isActive) {
                if (s.currentState) st.buttons |= 1u << i;
                if (s.changedSinceLastSync && s.currentState) x.presses[i]++;
            }
        }
        for (int h = 0; h < 2; h++)
            for (int k = 0; k < 2; k++) {
                XrActionStateFloat f{XR_TYPE_ACTION_STATE_FLOAT};
                gi.action = x.val[h][k];
                const float val = XR_SUCCEEDED(xrGetActionStateFloat(x.session, &gi, &f)) && f.isActive ? f.currentState : 0.0f;
                (k ? st.squeeze : st.trigger)[h] = val;
            }
        Q3Haptic hz[2];
        {
            std::lock_guard<std::mutex> lk(g_hapticMutex);
            memcpy(hz, g_haptic, sizeof hz);
            memset(g_haptic, 0, sizeof g_haptic);
        }
        for (int h = 0; h < 2; h++) {
            if (!(hz[h].amplitude > 0)) continue;
            XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
            hi.action = x.haptic[h];
            XrHapticVibration hv{XR_TYPE_HAPTIC_VIBRATION};
            hv.amplitude = hz[h].amplitude;
            hv.duration = (XrDuration)(hz[h].seconds * 1e9);
            hv.frequency = XR_FREQUENCY_UNSPECIFIED;
            xrApplyHapticFeedback(x.session, &hi, (const XrHapticBaseHeader*)&hv);
        }
    }
    memcpy(st.presses, x.presses, sizeof st.presses);
}

// Le a faixa na linha row de tex (janela ou copia; as duas com a linha 0 = topo), a partir da coluna x0. true = seq valido.
bool ReadStrip(Xr& x, GLuint tex, int row, uint32_t* seq, int x0 = 0) {
    if (!tex || x.texW < Q3_STRIP_BITS * Q3_STRIP_CELL || x.texH < 2) return false;
    glBindFramebuffer(GL_FRAMEBUFFER, x.stripFbo);
    glViewport(0, 0, Q3_STRIP_BITS, 1);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glUseProgram(x.stripProg);
    glUniform1i(x.uRow, row);
    glUniform1i(x.uCell, Q3_STRIP_CELL);
    glUniform1i(x.uX0, x0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glBindVertexArray(x.vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    unsigned char px[Q3_STRIP_BITS * 4];
    glReadPixels(0, 0, Q3_STRIP_BITS, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    uint64_t v = 0;
    for (int i = 0; i < Q3_STRIP_BITS; i++) {
        const int lum = (px[i * 4] + px[i * 4 + 1] + px[i * 4 + 2]) / 3;
        v = (v << 1) | (lum > 127 ? 1u : 0u);
    }
    const uint32_t mark = (uint32_t)(v >> 40) & 0xFF, s = (uint32_t)(v >> 8), chk = (uint32_t)v & 0xFF;
    if (mark != Q3_STRIP_MARK) return false;
    if ((((s >> 24) ^ (s >> 16) ^ (s >> 8) ^ s ^ 0x5Au) & 0xFF) != chk) return false;
    *seq = s;
    return true;
}

// Descobre o quadro em exibicao (faixa + dados que o mod mandou). false = sem dados do mod (modo da Q2).
void UpdateFrame(Xr& x) {
    uint32_t seq = 0;
    const int lastRow = (x.winH > 0 && x.winH <= x.texH ? x.winH : x.texH) - 1;
    if (!ReadStrip(x, x.tex, lastRow - Q3_STRIP_ROWS / 2, &seq)) {
        if (x.decodeFails++ % 360 == 0) {
            uint32_t s2 = 0;
            const bool top = ReadStrip(x, x.tex, Q3_STRIP_ROWS / 2, &s2);
            LOGI("faixa: nao lida na ultima linha (%u falhas)%s", x.decodeFails, top ? "; LIDA NA PRIMEIRA: imagem invertida" : "");
        }
        return;
    }
    Q3Frame f;
    {
        std::lock_guard<std::mutex> lk(g_frameMutex);
        f = g_frames[seq % kRing];
    }
    if (f.magic != Q3_FRAME_MAGIC || f.seq != seq) {
        if (x.missing++ % 360 == 0) LOGI("faixa: seq %u sem dados do mod (%u vezes)", seq, x.missing);
        return;
    }
    if (!x.haveFrame || f.mode != x.frame.mode) LOGI("quadro %u: modo %s, tan %.3f %.3f", seq, f.mode == Q3_MODE_STEREO ? "ESTEREO" : f.mode == Q3_MODE_PANEL ? "painel" : "nenhum", f.tanH, f.tanV);
    x.frame = f;
    x.haveFrame = true;
    x.decoded++;
}

// Qp-A2: textura propria do tamanho da janela (mesma orientacao: linha 0 = topo)
bool EnsureSnap(Xr& x) {
    if (x.snapTex && x.snapW == x.texW && x.snapH == x.texH) return true;
    DropSnap(x);
    glGenTextures(1, &x.snapTex);
    glBindTexture(GL_TEXTURE_2D, x.snapTex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, x.texW, x.texH);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    glGenFramebuffers(1, &x.snapFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, x.snapFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, x.snapTex, 0);
    const bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (!ok) { LOGE("FBO da copia incompleto"); DropSnap(x); return false; }
    x.snapW = x.texW; x.snapH = x.texH;
    LOGI("copia da janela: %dx%d", x.snapW, x.snapH);
    return true;
}

void CopyToSnap(Xr& x) {
    glBindFramebuffer(GL_FRAMEBUFFER, x.snapFbo);
    glViewport(0, 0, x.snapW, x.snapH);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glUseProgram(x.copyProg);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, x.tex);
    glBindVertexArray(x.vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

// Qp-A2: os outros tres cantos (direita embaixo, esquerda em cima, direita em cima) tem o mesmo seq do rodape esquerdo?
// 0 = sim, 1 = algum difere (imagem com partes de quadros diferentes), -1 = sem faixa nos cantos (mod antigo).
int CornersMatch(Xr& x, GLuint tex, int botRow, int topRow, int rightX, uint32_t seq) {
    const int rows[3] = {botRow, topRow, topRow}, xs[3] = {rightX, 0, rightX};
    for (int i = 0; i < 3; i++) {
        uint32_t s = 0;
        if (!ReadStrip(x, tex, rows[i], &s, xs[i])) return i == 0 ? -1 : 1;
        if (s != seq) return 1;
    }
    return 0;
}

// Qp-A2: aceita um quadro novo so se estiver inteiro (faixa igual nos quatro cantos, na janela e na copia).
// true = x.frame e a copia mudaram: redesenhar os olhos/painel a partir de snapTex.
bool UpdateFrameSync(Xr& x) {
    const int lastRow = (x.winH > 0 && x.winH <= x.texH ? x.winH : x.texH) - 1, botRow = lastRow - Q3_STRIP_ROWS / 2, topRow = Q3_STRIP_ROWS / 2;
    const int rightX = (x.winW > 0 && x.winW <= x.texW ? x.winW : x.texW) - Q3_STRIP_BITS * Q3_STRIP_CELL;
    uint32_t sb = 0;
    if (!ReadStrip(x, x.tex, botRow, &sb)) {
        if (x.decodeFails++ % 360 == 0) LOGI("faixa: nao lida no rodape (%u falhas)", x.decodeFails);
        return false;
    }
    if (sb == x.shownSeq && x.haveFrame) return false;   // nada novo
    const int cm = CornersMatch(x, x.tex, botRow, topRow, rightX, sb);
    const bool corners = cm >= 0;
    if (!corners) { if (x.noTop++ % 360 == 0) LOGI("faixa: sem faixa nos cantos (mod antigo?): aceito so pelo rodape (%u vezes)", x.noTop); }
    else if (cm) { x.tornLive++; return false; }   // o Vortek esta escrevendo: tenta no proximo quadro do headset
    Q3Frame f;
    {
        std::lock_guard<std::mutex> lk(g_frameMutex);
        f = g_frames[sb % kRing];
    }
    if (f.magic != Q3_FRAME_MAGIC || f.seq != sb) {
        if (x.missing++ % 360 == 0) LOGI("faixa: seq %u sem dados do mod (%u vezes)", sb, x.missing);
        return false;
    }
    if (!EnsureSnap(x)) return false;
    CopyToSnap(x);
    uint32_t cb = 0;
    if (!ReadStrip(x, x.snapTex, botRow, &cb) || cb != sb || (corners && CornersMatch(x, x.snapTex, botRow, topRow, rightX, sb) != 0)) { x.tornCopy++; return false; }
    if (!x.haveFrame || f.mode != x.frame.mode) LOGI("quadro %u: modo %s, tan %.3f %.3f", sb, f.mode == Q3_MODE_STEREO ? "ESTEREO" : f.mode == Q3_MODE_PANEL ? "painel" : "nenhum", f.tanH, f.tanV);
    x.frame = f;
    x.haveFrame = true;
    x.shownSeq = sb;
    x.decoded++;
    x.fresh++;
    return true;
}

// Desenha a imagem (u de off a off+scale) num swapchain.
void Blit(Xr& x, Sc& sc, float off, float scale, GLuint src) {
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    xrAcquireSwapchainImage(sc.swapchain, &ai, &idx);
    XrSwapchainImageWaitInfo wsi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wsi.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(sc.swapchain, &wsi);
    glBindFramebuffer(GL_FRAMEBUFFER, sc.fbos[idx]);
    glViewport(0, 0, sc.w, sc.h);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glUseProgram(x.prog);
    glUniform2f(x.uOffScale, off, scale);
    glUniform1f(x.uMaskV, x.texH > 0 ? 1.0f - (float)Q3_STRIP_ROWS / (float)x.texH : 2.0f);
    glUniform1f(x.uMaskT, x.texH > 0 ? (float)Q3_STRIP_ROWS / (float)x.texH : -1.0f);
    glUniform1i(x.uLinear, x.linear ? 1 : 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, src);
    glBindVertexArray(x.vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(sc.swapchain, &ri);
}

// Q4: cria a textura da vinheta uma vez (a ultima imagem liberada fica valendo para a camada)
bool InitVignette(Xr& x) {
    if (!MakeSwapchain(x, x.vig, kVigN, kVigN, "vinheta")) return false;
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(xrAcquireSwapchainImage(x.vig.swapchain, &ai, &idx))) return false;
    XrSwapchainImageWaitInfo wsi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wsi.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(x.vig.swapchain, &wsi);
    glBindFramebuffer(GL_FRAMEBUFFER, x.vig.fbos[idx]);
    glViewport(0, 0, kVigN, kVigN);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glUseProgram(x.vigProg);
    glUniform3f(x.uVig, kVigClear, kVigEdge, (float)kVigN);
    glBindVertexArray(x.vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(x.vig.swapchain, &ri);
    LOGI("vinheta pronta");
    return true;
}

// Q4: pose dos controles no instante do display (mesma amostra dos olhos). Chamar depois do xrSyncActions.
void LocateHands(Xr& x, XrTime t, Q3State& st) {
    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    for (int h = 0; h < 2; h++) {
        bool ok = false;
        if (x.actionsOk && (st.flags & 4u) && x.poseSpace[h][0] && x.poseSpace[h][1]) {
            XrSpaceLocation g{XR_TYPE_SPACE_LOCATION}, a{XR_TYPE_SPACE_LOCATION};
            ok = XR_SUCCEEDED(xrLocateSpace(x.poseSpace[h][0], x.local, t, &g)) && XR_SUCCEEDED(xrLocateSpace(x.poseSpace[h][1], x.local, t, &a)) &&
                 (g.locationFlags & need) == need && (a.locationFlags & need) == need;
            if (ok) {
                st.hand[h][0] = g.pose.position.x; st.hand[h][1] = g.pose.position.y; st.hand[h][2] = g.pose.position.z;
                st.hand[h][3] = a.pose.orientation.x; st.hand[h][4] = a.pose.orientation.y; st.hand[h][5] = a.pose.orientation.z; st.hand[h][6] = a.pose.orientation.w;
                st.flags |= 8u << h;
            }
        }
        static int logs = 0;
        if ((int)ok != x.handLog[h]) { x.handLog[h] = ok; if (logs++ < 60) LOGI("pose do controle %s %s", h ? "direito" : "esquerdo", ok ? "VALIDA" : "invalida"); }
    }
}

void Clear(Sc& sc, float r, float g, float b) {
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    xrAcquireSwapchainImage(sc.swapchain, &ai, &idx);
    XrSwapchainImageWaitInfo wsi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wsi.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(sc.swapchain, &wsi);
    glBindFramebuffer(GL_FRAMEBUFFER, sc.fbos[idx]);
    glClearColor(r, g, b, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(sc.swapchain, &ri);
}

// Q6: legenda 3D no espaco LOCAL (mesma logica do mod no PC): segue a posicao da cabeca; no giro so depois de followDeg, deslizando
// ate a frente. A imagem e reenviada ao swapchain quando o texto ou o passo do fade mudam. false = nada a mostrar.
bool SubLayer(Xr& x, const XrPosef& head, bool headValid, XrCompositionLayerQuad& q) {
    Q3Sub h; bool fresh = false;
    {
        std::lock_guard<std::mutex> lk(g_subMutex);
        h = g_subHdr;
        if (g_subImgNew) { x.subFull.swap(g_subImg); x.subW = (int)h.w; x.subH = (int)h.h; g_subImgNew = false; fresh = true; }
    }
    const double now = NowSec();
    const float dt = x.subT > 0 ? (float)std::fmin(0.1, now - x.subT) : 0.0f;
    x.subT = now;
    if (h.magic != Q3_SUB_MAGIC || x.subFailed || !headValid || h.alpha <= 0.0f || x.subFull.empty() || x.subW <= 0) { x.subShown = false; return false; }
    // direcao da cabeca: -Z rodado pelo quaternion
    const XrQuaternionf& o = head.orientation;
    const float fx = -2.0f * (o.x * o.z + o.w * o.y), fz = -(1.0f - 2.0f * (o.x * o.x + o.y * o.y));
    const bool level = fx * fx + fz * fz > 0.05f;
    const float headYaw = level ? std::atan2(-fx, -fz) : x.subYaw;
    if (!x.subShown) { x.subYaw = headYaw; x.subFollowing = false; }
    float diff = headYaw - x.subYaw;
    while (diff > 3.14159265f) diff -= 6.2831853f;
    while (diff < -3.14159265f) diff += 6.2831853f;
    if (std::fabs(diff) > h.followDeg / 57.29578f) x.subFollowing = true;
    if (x.subFollowing) { x.subYaw += diff * (1.0f - std::exp(-4.0f * dt)); if (std::fabs(diff) < 0.05f) x.subFollowing = false; }
    if (h.serial != x.subDone || fresh) {
        if (!x.sub.swapchain && !MakeSwapchain(x, x.sub, x.subW, x.subH, "legenda")) { x.subFailed = true; LOGE("legenda 3D desligada (falha ao criar o swapchain)"); return false; }
        const unsigned k = (unsigned)(h.alpha * 256 + 0.5f);
        const size_t n = (size_t)x.subW * x.subH * 4, row = (size_t)x.subW * 4;
        x.subTmp.resize(n);
        for (int r = 0; r < x.subH; r++) {   // GL: linha 0 = embaixo; os dados vem de cima para baixo
            const unsigned char* s = x.subFull.data() + (size_t)(x.subH - 1 - r) * row; unsigned char* d = x.subTmp.data() + (size_t)r * row;
            if (k >= 256) memcpy(d, s, row); else for (size_t i = 0; i < row; i++) d[i] = (unsigned char)(s[i] * k >> 8);   // pre-multiplicada: os 4 canais
        }
        uint32_t idx = 0;
        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        XrSwapchainImageWaitInfo wsi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wsi.timeout = 100 * 1000000LL;
        if (XR_FAILED(xrAcquireSwapchainImage(x.sub.swapchain, &ai, &idx)) || xrWaitSwapchainImage(x.sub.swapchain, &wsi) != XR_SUCCESS) return false;
        glBindTexture(GL_TEXTURE_2D, x.sub.images[idx].image);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, x.subW, x.subH, GL_RGBA, GL_UNSIGNED_BYTE, x.subTmp.data());
        glBindTexture(GL_TEXTURE_2D, 0);
        glFlush();
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(x.sub.swapchain, &ri);
        x.subDone = h.serial;
        static bool logged = false; if (!logged) { logged = true; LOGI("legenda 3D pronta (%dx%d)", x.subW, x.subH); }
    }
    if (!x.sub.swapchain) return false;
    x.subShown = true;
    const float p = h.pitchDeg / 57.29578f, hd = h.distM * std::cos(p);
    const float cy = std::cos(x.subYaw / 2), sy = std::sin(x.subYaw / 2), cp = std::cos(-p / 2), sp = std::sin(-p / 2);
    q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = x.local;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = x.sub.swapchain;
    q.subImage.imageRect = {{0, 0}, {x.sub.w, x.sub.h}};
    q.pose.orientation = {cy * sp, sy * cp, -sy * sp, cy * cp};
    q.pose.position = {head.position.x - std::sin(x.subYaw) * hd, head.position.y - h.distM * std::sin(p), head.position.z - std::cos(x.subYaw) * hd};
    q.size = {h.widthM, h.widthM * (float)x.subH / (float)x.subW};
    return true;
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
    const bool headValid = (hl.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0 && nv == 2;

    Q3State st{};
    st.magic = Q3_STATE_MAGIC;
    st.frame = frameIndex;
    st.displayTime = fs.predictedDisplayTime;
    CopyPose(st.head, hl.pose);
    for (int e = 0; e < 2; e++) {
        CopyPose(st.eye[e], views[e].pose);
        st.fov[e][0] = views[e].fov.angleLeft;
        st.fov[e][1] = views[e].fov.angleRight;
        st.fov[e][2] = views[e].fov.angleUp;
        st.fov[e][3] = views[e].fov.angleDown;
    }
    st.sessionState = (uint32_t)x.state;
    st.flags = (headValid ? 1u : 0u) | (x.tex ? 2u : 0u);
    SyncControls(x, st);
    LocateHands(x, fs.predictedDisplayTime, st);
    // rodada 20: clique dos dois analogicos juntos inicia o ciclo de clock; o nivel em uso vai ao mod nos bits 5-7
    const uint32_t sticks = (1u << 5) | (1u << 6);
    if (x.setPerf && x.cycleOk && x.cycleStart == 0 && (st.buttons & sticks) == sticks) {
        x.cycleStart = NowSec();
        x.cycleShown = 0;
        LOGI("perf: ciclo iniciado (base %.0f s, depois niveis 1, 2, 3)", kCycleStep);
        Buzz(0.5f, 0.15f);
    }
    if (x.perfLevel > 0) st.flags |= (uint32_t)(x.perfLevel + 1) << 5;
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        g_state = st;
    }

    XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                               {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD}, vig{XR_TYPE_COMPOSITION_LAYER_QUAD}, subq{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const XrCompositionLayerBaseHeader* layers[3] = {nullptr, nullptr, nullptr};
    uint32_t layerCount = 0;

    if (fs.shouldRender && nv == 2 && (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {
        bool fresh = true;   // sem sync: redesenha a cada quadro do headset direto da janela (como na Q3/Q4)
        if (x.tex) { if (x.sync) fresh = UpdateFrameSync(x); else UpdateFrame(x); }
        const bool mod = x.tex && x.haveFrame;
        const bool fromSnap = mod && x.sync && x.snapTex;   // Qp-A2: olhos e painel saem da copia conferida
        const GLuint src = fromSnap ? x.snapTex : x.tex;
        if (mod && x.frame.mode == Q3_MODE_PANEL) {
            if (!x.panel.swapchain) MakeSwapchain(x, x.panel, x.texW > 0 ? x.texW : 1024, x.texH > 0 ? x.texH : 768, "painel");
            if (x.panel.swapchain) {
                if (!fromSnap || fresh || !x.panelDrawn) { Blit(x, x.panel, 0.0f, 1.0f, src); x.panelDrawn = true; }   // sem quadro novo: a imagem anterior do swapchain vale
                quad.space = x.local;
                quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                quad.subImage.swapchain = x.panel.swapchain;
                quad.subImage.imageRect = {{0, 0}, {x.panel.w, x.panel.h}};
                quad.pose = ToPose(x.frame.quad);
                quad.size = {x.frame.quadSize[0], x.frame.quadSize[1]};
                layers[0] = (XrCompositionLayerBaseHeader*)&quad;
                layerCount = 1;
            }
        } else {
            // estereo do mod: pose de cada olho com que o quadro foi desenhado + FOV simetrico; sem mod: modo da Q2
            const bool st3 = mod && x.frame.mode == Q3_MODE_STEREO;
            const float aH = st3 ? std::atan(x.frame.tanH) : 0.0f, aV = st3 ? std::atan(x.frame.tanV) : 0.0f;
            for (int e = 0; e < 2; e++) {
                Sc& sc = x.eyes[e];
                if (x.tex) { if (!fromSnap || fresh || !x.eyesDrawn) Blit(x, sc, e == 0 ? 0.0f : 0.5f, 0.5f, src); }
                else if (e == 0) Clear(sc, 0.05f, 0.25f, 0.05f);  // sem janela: verde escuro / roxo escuro
                else Clear(sc, 0.25f, 0.05f, 0.25f);
                pv[e].pose = st3 ? ToPose(x.frame.eye[e]) : views[e].pose;
                pv[e].fov = st3 ? XrFovf{-aH, aH, aV, -aV} : views[e].fov;
                pv[e].subImage.swapchain = sc.swapchain;
                pv[e].subImage.imageRect.offset = {0, 0};
                pv[e].subImage.imageRect.extent = {sc.w, sc.h};
            }
            if (x.tex) x.eyesDrawn = true;
            proj.space = x.local;
            proj.viewCount = 2;
            proj.views = pv;
            layers[0] = (XrCompositionLayerBaseHeader*)&proj;
            layerCount = 1;
            // Q4: vinheta presa a cabeca por cima do estereo; abre/fecha a 6/s como no PC
            const double now = NowSec();
            const float dt = x.vigT > 0 ? (float)std::fmin(0.1, now - x.vigT) : 0.0f, tgt = st3 ? x.frame.vignette : 0.0f, step = 6.0f * dt;
            x.vigT = now;
            x.vigCur += tgt > x.vigCur ? std::fmin(step, tgt - x.vigCur) : -std::fmin(step, x.vigCur - tgt);
            if (st3 && x.vigCur > 0.02f && !x.vigFailed) {
                if (!x.vigReady) { x.vigReady = InitVignette(x); x.vigFailed = !x.vigReady; if (x.vigFailed) LOGE("vinheta desligada (falha ao criar)"); }
                if (x.vigReady) {
                    const float sc = 1.0f + (1.0f - x.vigCur) * 2.2f;   // 1 = vinheta maxima; ~3 = anel fora do campo de visao
                    vig.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                    vig.space = x.view;
                    vig.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                    vig.subImage.swapchain = x.vig.swapchain;
                    vig.subImage.imageRect = {{0, 0}, {kVigN, kVigN}};
                    vig.pose.orientation = {0, 0, 0, 1};
                    vig.pose.position = {0, 0, -1.0f};
                    vig.size = {2 * kVigHalf * sc, 2 * kVigHalf * sc};
                    layers[layerCount++] = (XrCompositionLayerBaseHeader*)&vig;
                }
            }
            // Q6: legenda por cima de tudo (depois da vinheta, para nao escurece-la)
            if (st3 && SubLayer(x, hl.pose, headValid, subq)) layers[layerCount++] = (XrCompositionLayerBaseHeader*)&subq;
        }
    }

    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = layerCount;
    ei.layers = layers;
    xrEndFrame(x.session, &ei);
}

// Rodada 20 (P2): nivel de CPU e GPU pedido ao sistema. debug.cocxr.perf: vazio = maximo (padrao), 0 = padrao do sistema (nao pede),
// 1 = sustentado baixo, 2 = sustentado alto, 3 = maximo (boost), c = ciclo de teste. Lido a cada 1 s; o VrApi do logcat mostra o efeito.
void Buzz(float amp, float sec) {
    std::lock_guard<std::mutex> lk(g_hapticMutex);
    for (uint32_t h = 0; h < 2; h++) g_haptic[h] = {h, amp, sec};
}
void UpdatePerf(Xr& x) {
    const double now = NowSec();
    if (!x.setPerf || now - x.perfT < 1.0) return;
    x.perfT = now;
    char v[PROP_VALUE_MAX] = {};
    __system_property_get("debug.cocxr.perf", v);
    int lv = v[0] ? atoi(v) : 3;   // rodada 20: padrao = maximo (aprovado: ~17% menos tempo de CPU por desenho)
    x.cycleOk = v[0] == 'c';        // ciclo de teste pelo clique dos dois analogicos so com debug.cocxr.perf=c
    if (x.cycleStart > 0) {   // o ciclo manda; a propriedade e ignorada. Base kCycleStep s, depois maximo (3) por 60 s
        const double e = now - x.cycleStart;
        lv = e < kCycleStep ? 0 : 3;
        const int step = e < kCycleStep ? 0 : e < kCycleStep + 60 ? 1 : 2 + (int)(e - kCycleStep - 60);   // 2, 3, 4: tres pulsos fortes do fim
        if (step != x.cycleShown && step <= 4) {
            x.cycleShown = step;
            LOGI("perf: ciclo passo %d (nivel %d)", step, lv);
            if (step == 1) Buzz(0.3f, 0.1f);        // troca para o maximo: discreta
            else if (step >= 2) Buzz(1.0f, 0.5f);   // fim: tres pulsos fortes
        }
    }
    if (lv < 1 || lv > 3 || lv == x.perfLevel) {
        if (lv == 0 && x.perfLevel > 0) { LOGI("perf: pedido zerado; o nivel %d fica ate reiniciar o app", x.perfLevel); x.perfLevel = 0; }
        return;
    }
    const XrPerfSettingsLevelEXT lvl = lv == 1 ? XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT : lv == 2 ? XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT : XR_PERF_SETTINGS_LEVEL_BOOST_EXT;
    const XrResult rc = x.setPerf(x.session, XR_PERF_SETTINGS_DOMAIN_CPU_EXT, lvl);
    const XrResult rg = x.setPerf(x.session, XR_PERF_SETTINGS_DOMAIN_GPU_EXT, lvl);
    LOGI("perf: nivel %d pedido (CPU %d, GPU %d)", lv, (int)rc, (int)rg);
    x.perfLevel = lv;
}

void DestroySc(Sc& sc) {
    if (!sc.fbos.empty()) glDeleteFramebuffers((GLsizei)sc.fbos.size(), sc.fbos.data());
    if (sc.swapchain) xrDestroySwapchain(sc.swapchain);
    sc = Sc{};
}

void Shutdown(Xr& x) {
    if (x.dpy != EGL_NO_DISPLAY && x.ctx != EGL_NO_CONTEXT) DropImage(x);
    for (Sc& sc : x.eyes) DestroySc(sc);
    DestroySc(x.panel);
    DestroySc(x.vig);
    DestroySc(x.sub);
    for (auto& hs : x.poseSpace)
        for (XrSpace s : hs)
            if (s) xrDestroySpace(s);
    if (x.aset) xrDestroyActionSet(x.aset);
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
        uint32_t frame = 0, framesInSec = 0, decodedAt = 0, freshAt = 0, tornLiveAt = 0, tornCopyAt = 0;
        double last = NowSec();
        while (!g_quit) {
            HandleEvents(x);
            if (!x.running) { usleep(50000); continue; }
            UpdatePerf(x);
            Frame(x, ++frame);
            framesInSec++;
            double now = NowSec();
            if (now - last >= 1.0) {
                Q3State p;
                { std::lock_guard<std::mutex> lk(g_stateMutex); p = g_state; }
                LOGI("fps %.1f | faixa lida %u/s, quadro %u modo %u | cabeca %.3f %.3f %.3f | flags %u botoes %x | mao E %.2f %.2f %.2f D %.2f %.2f %.2f | vinheta %.2f",
                     framesInSec / (now - last), x.decoded - decodedAt, x.frame.seq, x.frame.mode, p.head[0], p.head[1],
                     p.head[2], p.flags, p.buttons, p.hand[0][0], p.hand[0][1], p.hand[0][2], p.hand[1][0], p.hand[1][1], p.hand[1][2], x.vigCur);
                // Qp-A2: quadros novos aceitos e descartados por estarem pela metade (na janela / na copia)
                LOGI("sync %d | quadros novos %u/s | pela metade: janela %u, copia %u", x.sync ? 1 : 0, x.fresh - freshAt, x.tornLive - tornLiveAt, x.tornCopy - tornCopyAt);
                freshAt = x.fresh; tornLiveAt = x.tornLive; tornCopyAt = x.tornCopy;
                {   // debug.cocxr.sync: vazio/1 = com sincronia (padrao), 0 = como na Q4 (le a janela a cada quadro do headset)
                    char v[PROP_VALUE_MAX] = {};
                    __system_property_get("debug.cocxr.sync", v);
                    const bool s = v[0] != '0';
                    if (s != x.sync) { x.sync = s; x.shownSeq = 0; x.eyesDrawn = x.panelDrawn = false; LOGI("sync: %s", s ? "LIGADA" : "desligada (como na Q4)"); }
                }
                decodedAt = x.decoded;
                framesInSec = 0;
                last = now;
            }
        }
    }
    Shutdown(x);
    g_vm->DetachCurrentThread();
}

// ---------------------------------------------------------------- TCP
bool RecvAll(int fd, void* dst, size_t n) {
    char* p = (char*)dst;
    while (n > 0) {
        ssize_t r = recv(fd, p, n, 0);
        if (r <= 0) return false;
        p += r;
        n -= (size_t)r;
    }
    return true;
}

void ClientThread(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    LOGI("ponte: cliente conectado (fd %d)", fd);
    uint32_t states = 0, frames = 0, haptics = 0;
    while (!g_quit) {
        pollfd pfd{fd, POLLIN, 0};
        int pr = poll(&pfd, 1, 500);
        if (pr == 0) continue;
        if (pr < 0) break;
        char c;
        if (recv(fd, &c, 1, 0) != 1) break;
        if (c == Q3_REQ_STATE) {
            Q3State s;
            { std::lock_guard<std::mutex> lk(g_stateMutex); s = g_state; }
            s.magic = Q3_STATE_MAGIC;
            if (send(fd, &s, sizeof(s), MSG_NOSIGNAL) != (ssize_t)sizeof(s)) break;
            states++;
        } else if (c == Q3_MSG_FRAME) {
            Q3Frame f;
            if (!RecvAll(fd, &f, sizeof f)) break;
            if (f.magic == Q3_FRAME_MAGIC) {
                std::lock_guard<std::mutex> lk(g_frameMutex);
                g_frames[f.seq % kRing] = f;
            }
            if ((++frames % 600) == 1) LOGI("ponte: quadro do mod #%u (seq %u modo %u)", frames, f.seq, f.mode);
        } else if (c == Q3_MSG_HAPTIC) {
            Q3Haptic h;
            if (!RecvAll(fd, &h, sizeof h)) break;
            if (h.hand < 2) {
                std::lock_guard<std::mutex> lk(g_hapticMutex);
                g_haptic[h.hand] = h;
            }
            haptics++;
        } else if (c == Q3_MSG_SUB) {
            Q3Sub h;
            if (!RecvAll(fd, &h, sizeof h)) break;
            if (h.magic != Q3_SUB_MAGIC || h.bytes > (16u << 20) || (h.bytes && h.bytes != h.w * h.h * 4u)) { LOGE("ponte: legenda invalida; fechando"); break; }
            std::vector<unsigned char> img(h.bytes);
            if (h.bytes && !RecvAll(fd, img.data(), h.bytes)) break;
            {
                std::lock_guard<std::mutex> lk(g_subMutex);
                g_subHdr = h;
                if (h.bytes) { g_subImg.swap(img); g_subImgNew = true; }
            }
            static unsigned subs = 0; if (subs++ < 40) LOGI("ponte: legenda 3D #%u (alpha %.1f, %u bytes)", subs, h.alpha, h.bytes);
        } else {
            LOGE("ponte: mensagem desconhecida 0x%02x; fechando", (unsigned char)c);
            break;
        }
    }
    close(fd);
    LOGI("ponte: cliente saiu (%u estados, %u quadros, %u vibracoes)", states, frames, haptics);
}

void PoseServerThread() {
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(Q3_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (sockaddr*)&a, sizeof(a)) != 0 || listen(ls, 4) != 0) {
        LOGE("ponte: bind/listen na porta %d falhou", Q3_PORT);
        close(ls);
        return;
    }
    LOGI("ponte: ouvindo 127.0.0.1:%d", Q3_PORT);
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
