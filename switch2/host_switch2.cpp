// My First Encyclopedia / LexiKIDS port: Switch 2 host (libounce, OunceVK). The game folder (where the nro was started
// from) holds the disc image, ka.ini, saved pictures and the log; nothing is read or written anywhere else.
// - display: the program's 640x480 8-bit screen -> BGRA staging buffer -> image -> blit 4:3 into a FIFO swap chain;
// - input: touch = mouse (move + left button), left stick moves the cursor, A/ZR = left button, B/ZL = right button,
//   X = Esc (skip intro), Y = F2 (music on/off), Minus = system keyboard (typed text -> WM_CHAR), + quits;
// - sound: the waveOut mixer + MIDI synth at the audout rate (48 kHz) stereo -> audout;
// - KALOAD: the engine's exit returns to lk_main, which runs Paint / restarts the engine as ACE.RET asks.
// No sockets, no clock or CPU changes, no extra memory mappings.
// - quitting (as the World Racing and New Vegas ports): started as an application (title takeover), the app asks the
//   system to end its whole process (ISelfController::Exit), so every thread, the sound, the GPU and every service
//   session close with it; nothing stays open inside the homebrew loader from one launch to the next. In applet mode
//   (album) it still returns to the homebrew menu.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <switch.h>
#include <math.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_vi.h>

extern "C" {
#include "lk_vfs.h"
#include "lk_host.h"
#include "lk_win.h"
int __wrap_pthread_detach(unsigned long) { return 0; }
}

extern "C" {
extern u32 __nx_applet_exit_mode;
NX_NORETURN void __libnx_exit(int rc);
}

// the end of the app: see the header comment
[[noreturn]] void end_app(int code)
{
    fflush(nullptr);
    if (appletGetAppletType() == AppletType_Application)
    {
        __nx_applet_exit_mode = 1;      // libnx: ISelfController::Exit after its own cleanup
        __libnx_exit(code);
    }
    exit(code);
}

namespace {
// the game folder: the folder the nro was started from (argv[0] from the homebrew menu), else this default
static char kDir[512] = "sdmc:/switch/myfirstencyclopedia";
const uint32_t kW = 640, kH = 480;

void logl(const char* fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    lk_log("%s", b);
}

// ---- Vulkan ----------------------------------------------------------------------------------------------------------
struct
{
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D extent{1920, 1080};
    uint32_t nimg = 0;
    VkImage images[8];
    VkSemaphore acquired[2], rendered[8];
    VkFence fence[2];
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb[2];
    VkBuffer stage[2];
    VkDeviceMemory stage_mem[2];
    uint32_t* stage_ptr[2];
    VkImage src = VK_NULL_HANDLE;
    VkDeviceMemory src_mem = VK_NULL_HANDLE;
    uint32_t slot = 0;
    bool ok = false;
} g_vk;

bool vk_check(VkResult r, const char* what)
{
    if (r == VK_SUCCESS) return true;
    logl("[switch] %s failed: %d", what, (int)r);
    return false;
}
uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return 0;
}
void barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst,
             VkPipelineStageFlags ss, VkPipelineStageFlags ds)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
}

bool vk_init()
{
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "myfirstencyclopedia";
    app.apiVersion = VK_API_VERSION_1_1;
    const char* inst_ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_NN_VI_SURFACE_EXTENSION_NAME};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = inst_ext;
    if (!vk_check(vkCreateInstance(&ici, nullptr, &g_vk.inst), "vkCreateInstance")) return false;
    uint32_t n = 1;
    VkResult r = vkEnumeratePhysicalDevices(g_vk.inst, &n, &g_vk.phys);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !n) { logl("[switch] no Vulkan device"); return false; }
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &qn, nullptr);
    VkQueueFamilyProperties qf[16];
    if (qn > 16) qn = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &qn, qf);
    for (uint32_t i = 0; i < qn; ++i)
        if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { g_vk.family = i; break; }

    NWindow* win = nwindowGetDefault();
    nwindowSetDimensions(win, 1920, 1080);
    VkViSurfaceCreateInfoNN sci{VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN};
    sci.window = win;
    if (!vk_check(vkCreateViSurfaceNN(g_vk.inst, &sci, nullptr, &g_vk.surface), "vkCreateViSurfaceNN")) return false;

    const char* dev_ext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    float prio = 1;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, g_vk.family, 1, &prio};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = dev_ext;
    if (!vk_check(vkCreateDevice(g_vk.phys, &dci, nullptr, &g_vk.dev), "vkCreateDevice")) return false;
    vkGetDeviceQueue(g_vk.dev, g_vk.family, 0, &g_vk.queue);

    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, g_vk.surface, &caps);
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, nullptr);
    VkSurfaceFormatKHR fmts[32];
    if (nf > 32) nf = 32;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, fmts);
    if (nf) g_vk.format = fmts[0].format;
    for (uint32_t i = 0; i < nf; ++i)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) { g_vk.format = fmts[i].format; break; }
    if (caps.currentExtent.width != 0xffffffffu) g_vk.extent = caps.currentExtent;
    uint32_t count = caps.minImageCount < 3 ? 3 : caps.minImageCount;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    VkSwapchainCreateInfoKHR sw{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    sw.surface = g_vk.surface;
    sw.minImageCount = count;
    sw.imageFormat = g_vk.format;
    sw.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    sw.imageExtent = g_vk.extent;
    sw.imageArrayLayers = 1;
    sw.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sw.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sw.preTransform = caps.currentTransform;
    sw.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sw.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sw.clipped = VK_TRUE;
    if (!vk_check(vkCreateSwapchainKHR(g_vk.dev, &sw, nullptr, &g_vk.swapchain), "vkCreateSwapchainKHR")) return false;
    vkGetSwapchainImagesKHR(g_vk.dev, g_vk.swapchain, &g_vk.nimg, nullptr);
    if (g_vk.nimg > 8) g_vk.nimg = 8;
    vkGetSwapchainImagesKHR(g_vk.dev, g_vk.swapchain, &g_vk.nimg, g_vk.images);

    VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < g_vk.nimg; ++i) vkCreateSemaphore(g_vk.dev, &semi, nullptr, &g_vk.rendered[i]);
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = g_vk.family;
    vkCreateCommandPool(g_vk.dev, &pci, nullptr, &g_vk.pool);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = g_vk.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 2;
    vkAllocateCommandBuffers(g_vk.dev, &cai, g_vk.cb);
    for (int i = 0; i < 2; ++i)
    {
        vkCreateSemaphore(g_vk.dev, &semi, nullptr, &g_vk.acquired[i]);
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        vkCreateFence(g_vk.dev, &fci, nullptr, &g_vk.fence[i]);
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = kW * kH * 4;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        vkCreateBuffer(g_vk.dev, &bci, nullptr, &g_vk.stage[i]);
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(g_vk.dev, g_vk.stage[i], &mr);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (!vk_check(vkAllocateMemory(g_vk.dev, &mai, nullptr, &g_vk.stage_mem[i]), "vkAllocateMemory(stage)")) return false;
        vkBindBufferMemory(g_vk.dev, g_vk.stage[i], g_vk.stage_mem[i], 0);
        vkMapMemory(g_vk.dev, g_vk.stage_mem[i], 0, VK_WHOLE_SIZE, 0, (void**)&g_vk.stage_ptr[i]);
    }
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_B8G8R8A8_UNORM;
    ii.extent = {kW, kH, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!vk_check(vkCreateImage(g_vk.dev, &ii, nullptr, &g_vk.src), "vkCreateImage")) return false;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g_vk.dev, g_vk.src, &mr);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!vk_check(vkAllocateMemory(g_vk.dev, &mai, nullptr, &g_vk.src_mem), "vkAllocateMemory(image)")) return false;
    vkBindImageMemory(g_vk.dev, g_vk.src, g_vk.src_mem, 0);
    logl("[switch] swap chain %ux%u, %u images, format %d", g_vk.extent.width, g_vk.extent.height, g_vk.nimg, (int)g_vk.format);
    g_vk.ok = true;
    return true;
}

// 4:3 area inside the swap chain image
void view_rect(int32_t* x0, int32_t* y0, int32_t* x1, int32_t* y1)
{
    int32_t W = (int32_t)g_vk.extent.width, H = (int32_t)g_vk.extent.height;
    int32_t w = H * 4 / 3;
    if (w > W) w = W;
    int32_t h = w * 3 / 4;
    *x0 = (W - w) / 2; *y0 = (H - h) / 2; *x1 = *x0 + w; *y1 = *y0 + h;
}

// ---- sound -----------------------------------------------------------------------------------------------------------
const uint32_t kAudioBlock = 1024, kAudioBuffers = 3;
AudioOutBuffer g_aout[kAudioBuffers];
Thread g_audio_thread;
Mutex g_audio_mutex;
volatile bool g_exiting = false;
void audio_fill(AudioOutBuffer& b)
{
    host_audio_lock();
    lk_audio_mix((int16_t*)b.buffer, (int)kAudioBlock);
    host_audio_unlock();
    b.data_size = kAudioBlock * 4;
    b.data_offset = 0;
    audoutAppendAudioOutBuffer(&b);
}
void audio_thread(void*)
{
    for (auto& b : g_aout) audio_fill(b);
    while (!g_exiting)
    {
        AudioOutBuffer* released = nullptr;
        u32 count = 0;
        Result rc = audoutWaitPlayFinish(&released, &count, 100000000ull);
        while (R_SUCCEEDED(rc) && released && count)
        {
            audio_fill(*released);
            released = nullptr;
            count = 0;
            rc = audoutGetReleasedAudioOutBuffer(&released, &count);
        }
    }
}
void audio_init()
{
    mutexInit(&g_audio_mutex);
    Result rc = audoutInitialize();
    if (R_FAILED(rc)) { logl("[switch] audoutInitialize failed: 0x%x (no sound)", rc); return; }
    if (audoutGetChannelCount() != 2 || audoutGetPcmFormat() != PcmFormat_Int16)
    {
        logl("[switch] audout format %u Hz %u ch %d unexpected (no sound)", audoutGetSampleRate(), audoutGetChannelCount(),
             (int)audoutGetPcmFormat());
        return;
    }
    lk_audio_out_rate = (int)audoutGetSampleRate();
    const uint32_t bytes = (kAudioBlock * 4 + 0xfff) & ~0xfffu;
    for (auto& b : g_aout)
    {
        b = AudioOutBuffer{};
        b.buffer = aligned_alloc(0x1000, bytes);
        b.buffer_size = bytes;
        memset(b.buffer, 0, bytes);
    }
    if (R_FAILED(audoutStartAudioOut())) { logl("[switch] audoutStartAudioOut failed (no sound)"); return; }
    if (R_FAILED(threadCreate(&g_audio_thread, audio_thread, nullptr, nullptr, 0x10000, 0x2B, -2)) ||
        R_FAILED(threadStart(&g_audio_thread)))
    {
        logl("[switch] audio thread failed (no sound)");
        return;
    }
    logl("[switch] sound: audout %d Hz stereo", lk_audio_out_rate);
}

// ---- input -----------------------------------------------------------------------------------------------------------
PadState g_pad;
float g_cx = kW / 2, g_cy = kH / 2;
bool g_touch_down = false, g_a_down = false, g_b_down = false;
host_event g_evq[512];
int g_evh, g_evt;
void push_ev(int type, int x, int y, int key = 0)
{
    int n = (g_evt + 1) % 512;
    if (n == g_evh) return;
    g_evq[g_evt] = host_event{type, x, y, key};
    g_evt = n;
}
// Minus: the system keyboard; the text goes to the program as WM_CHAR (Windows-1252), e.g. for Paint's text tool
void open_keyboard()
{
    SwkbdConfig kbd;
    if (R_FAILED(swkbdCreate(&kbd, 0))) { logl("[switch] keyboard not available"); return; }
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetGuideText(&kbd, "Text");
    swkbdConfigSetStringLenMax(&kbd, 60);
    char out[256] = {};
    Result rc = swkbdShow(&kbd, out, sizeof out);
    swkbdClose(&kbd);
    if (R_FAILED(rc)) return;
    for (const unsigned char* p = (const unsigned char*)out; *p;)
    {
        uint32_t cp = *p++;
        if (cp >= 0xc0)
        {
            int more = cp >= 0xf0 ? 3 : cp >= 0xe0 ? 2 : 1;
            cp &= 0x3f >> more;
            for (int i = 0; i < more && (*p & 0xc0) == 0x80; i++) cp = (cp << 6) | (*p++ & 0x3f);
        }
        int c = cp < 0x80 || (cp >= 0xa0 && cp <= 0xff) ? (int)cp : cp == 0x20ac ? 0x80 : '?';
        push_ev(HEV_CHAR, 0, 0, c);
    }
}
void poll_input()
{
    if (!appletMainLoop()) { logl("[switch] the system asked the app to close"); host_exit(0); }
    padUpdate(&g_pad);
    u64 k = padGetButtons(&g_pad);
    if (k & HidNpadButton_Plus) { logl("[switch] + pressed: quit"); host_exit(0); }
    // touch: the screen point under the finger (touch coordinates are 1280x720 for the whole screen)
    HidTouchScreenState ts{};
    bool touching = false;
    if (hidGetTouchScreenStates(&ts, 1) && ts.count > 0)
    {
        int32_t x0, y0, x1, y1;
        view_rect(&x0, &y0, &x1, &y1);
        float sx = ts.touches[0].x * (float)g_vk.extent.width / 1280.f, sy = ts.touches[0].y * (float)g_vk.extent.height / 720.f;
        float gx = (sx - x0) * kW / (float)(x1 - x0), gy = (sy - y0) * kH / (float)(y1 - y0);
        if (gx >= 0 && gy >= 0 && gx < kW && gy < kH)
        {
            touching = true;
            g_cx = gx; g_cy = gy;
            push_ev(HEV_MOUSEMOVE, (int)g_cx, (int)g_cy);
            if (!g_touch_down) push_ev(HEV_LDOWN, (int)g_cx, (int)g_cy);
        }
    }
    if (!touching && g_touch_down) push_ev(HEV_LUP, (int)g_cx, (int)g_cy);
    g_touch_down = touching;
    // left stick: cursor. The speed is per second, not per poll: the program polls input at very different rates
    // (many times per frame in busy loops), so a fixed step per poll made the cursor race.
    {
        static u64 last;
        u64 now = armGetSystemTick();
        float dt = last ? (float)armTicksToNs(now - last) / 1e9f : 0.f;
        last = now;
        if (dt > 0.05f) dt = 0.05f;
        HidAnalogStickState l = padGetStickPos(&g_pad, 0);
        float fx = l.x / 32767.f, fy = -l.y / 32767.f;
        float mag = sqrtf(fx * fx + fy * fy);
        const float dead = 0.15f;
        if (mag > dead)
        {
            float m = (mag > 1.f ? 1.f : mag);
            float t = (m - dead) / (1.f - dead);
            // gentle curve: slow and precise near the center, full tilt crosses the 640 px screen in about 1.3 s
            float speed = 40.f + 460.f * t * t;
            int ox = (int)g_cx, oy = (int)g_cy;
            g_cx += fx / mag * speed * dt;
            g_cy += fy / mag * speed * dt;
            if (g_cx < 0) g_cx = 0;
            if (g_cy < 0) g_cy = 0;
            if (g_cx > kW - 1) g_cx = kW - 1;
            if (g_cy > kH - 1) g_cy = kH - 1;
            if ((int)g_cx != ox || (int)g_cy != oy) push_ev(HEV_MOUSEMOVE, (int)g_cx, (int)g_cy);
        }
    }
    bool a = (k & (HidNpadButton_A | HidNpadButton_ZR)) != 0, b = (k & (HidNpadButton_B | HidNpadButton_ZL)) != 0;
    if (a != g_a_down) push_ev(a ? HEV_LDOWN : HEV_LUP, (int)g_cx, (int)g_cy);
    if (b != g_b_down) push_ev(b ? HEV_RDOWN : HEV_RUP, (int)g_cx, (int)g_cy);
    g_a_down = a;
    g_b_down = b;
    // keys: X = Esc (skips intros and movies), Y = F2 (the game's own music on/off switch)
    u64 down = padGetButtonsDown(&g_pad), up = padGetButtonsUp(&g_pad);
    if (down & HidNpadButton_X) push_ev(HEV_KEYDOWN, 0, 0, 0x1b);
    if (up & HidNpadButton_X) push_ev(HEV_KEYUP, 0, 0, 0x1b);
    if (down & HidNpadButton_Y) push_ev(HEV_KEYDOWN, 0, 0, 0x71);
    if (up & HidNpadButton_Y) push_ev(HEV_KEYUP, 0, 0, 0x71);
    if (down & HidNpadButton_Minus) open_keyboard();
}
u64 g_t0;
UEvent g_exit_event;
int g_exit_code;
Thread g_guest_thread;
char g_cmd[256] = "TREE\\START.PAC";
} // namespace

// ---- lk_host.h -------------------------------------------------------------------------------------------------------
extern "C" {
const char* host_base_dir(void) { return kDir; }
void* host_alloc_guest(uint32_t size) { return aligned_alloc(0x1000, size); }
uint32_t host_ticks_ms(void) { return (uint32_t)(armTicksToNs(armGetSystemTick() - g_t0) / 1000000ull); }
void host_sleep_ms(uint32_t ms) { svcSleepThread((int64_t)ms * 1000000ll); }
void host_fatal(const char* msg) { lk_log("FATAL: %s", msg); }
_Noreturn void host_exit(int code)
{
    g_exiting = true;
    lk_log("[switch] exit (%d)", code);
    fflush(nullptr);
    if (g_vk.ok) vkDeviceWaitIdle(g_vk.dev);
    // the program runs on its own thread (big stack): the main thread ends the app
    g_exit_code = code;
    ueventSignal(&g_exit_event);
    threadExit();
}
void host_audio_start(void) {}
void host_audio_lock(void) { mutexLock(&g_audio_mutex); }
void host_audio_unlock(void) { mutexUnlock(&g_audio_mutex); }

int host_poll_event(host_event* ev)
{
    if (g_evh == g_evt) poll_input();
    if (g_evh == g_evt) return 0;
    *ev = g_evq[g_evh];
    g_evh = (g_evh + 1) % 512;
    return 1;
}

void host_present(const uint8_t* pix, int pitch, int w, int h, const uint32_t* pal)
{
    if (!g_vk.ok) return;
    uint32_t s = g_vk.slot;
    vkWaitForFences(g_vk.dev, 1, &g_vk.fence[s], VK_TRUE, UINT64_MAX);
    // palette 0x00BBGGRR -> BGRA
    uint32_t bgra[256];
    for (int i = 0; i < 256; ++i)
    {
        uint32_t c = pal[i];
        bgra[i] = 0xff000000u | ((c & 0xff) << 16) | (c & 0xff00) | ((c >> 16) & 0xff);
    }
    uint32_t* dst = g_vk.stage_ptr[s];
    for (int y = 0; y < h && y < (int)kH; ++y)
        for (int x = 0; x < w && x < (int)kW; ++x) dst[y * kW + x] = bgra[pix[y * pitch + x]];

    uint32_t img;
    VkResult r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, g_vk.acquired[s], VK_NULL_HANDLE, &img);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR)
    {
        static int warned;
        if (warned++ < 5) logl("[switch] vkAcquireNextImageKHR: %d", (int)r);
        return;
    }
    vkResetFences(g_vk.dev, 1, &g_vk.fence[s]);
    VkCommandBuffer cb = g_vk.cb[s];
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);
    barrier(cb, g_vk.src, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy bic{};
    bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bic.imageExtent = {kW, kH, 1};
    vkCmdCopyBufferToImage(cb, g_vk.stage[s], g_vk.src, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    barrier(cb, g_vk.src, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImage sc = g_vk.images[img];
    barrier(cb, sc, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkClearColorValue black{};
    VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, sc, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
    VkImageBlit b{};
    b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[1] = {(int32_t)kW, (int32_t)kH, 1};
    b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    int32_t x0, y0, x1, y1;
    view_rect(&x0, &y0, &x1, &y1);
    b.dstOffsets[0] = {x0, y0, 0};
    b.dstOffsets[1] = {x1, y1, 1};
    vkCmdBlitImage(cb, g_vk.src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                   VK_FILTER_LINEAR);
    barrier(cb, sc, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    vkEndCommandBuffer(cb);
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &g_vk.acquired[s];
    si.pWaitDstStageMask = &ws;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &g_vk.rendered[img];
    vkQueueSubmit(g_vk.queue, 1, &si, g_vk.fence[s]);
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &g_vk.rendered[img];
    pi.swapchainCount = 1;
    pi.pSwapchains = &g_vk.swapchain;
    pi.pImageIndices = &img;
    vkQueuePresentKHR(g_vk.queue, &pi);
    g_vk.slot = (s + 1) % 2;
}
} // extern "C"

// the program (ACER.EXE from the user's disc image), loaded by lk_boot
static uint8_t* g_img;
static uint32_t g_imglen;

int main(int argc, char** argv)
{
    if (argc > 0 && argv[0] && strchr(argv[0], '/'))
    {
        const char* a = argv[0];
        if (!strncmp(a, "sdmc:", 5) || a[0] == '/')
        {
            snprintf(kDir, sizeof kDir, "%s%s", a[0] == '/' ? "sdmc:" : "", a);
            char* sl = strrchr(kDir, '/');
            if (sl && sl > strchr(kDir, '/')) *sl = 0;
        }
    }
    g_t0 = armGetSystemTick();
    mkdir(kDir, 0777);
    chdir(kDir);
    lk_log("[switch] game folder %s (argv[0] %s)", kDir, argc > 0 && argv[0] ? argv[0] : "-");
    lk_log("[switch] My First Encyclopedia / LexiKIDS, Switch 2 build %s %s, applet type %d", __DATE__, __TIME__, (int)appletGetAppletType());
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);
    // touch coordinates: ask for a fixed 1280x720 range (the default on older firmware), mapped in poll_input
    Result trc = hidSetTouchScreenOutputRanges(1280, 720);
    if (R_FAILED(trc)) lk_log("[switch] hidSetTouchScreenOutputRanges: 0x%x (using the default range)", trc);
    hidInitializeTouchScreen();
    audio_init();
    if (!vk_init()) { lk_log("[switch] no Vulkan: nothing can be shown"); end_app(4); }
    char err[512];
    if (!lk_boot(kDir, &g_img, &g_imglen, g_cmd, sizeof g_cmd, err, sizeof err))
    {
        lk_log("[switch] %s", err);
        ErrorApplicationConfig ec;
        errorApplicationCreate(&ec, "My First Encyclopedia: no disc image found.",
                               "Copy your My First Encyclopedia or LexiKIDS disc image (.iso, or .cue + .bin)\n"
                               "into the same folder as the .nro file and start it again.");
        errorApplicationShow(&ec);
        end_app(1);
    }
    ueventCreate(&g_exit_event, false);
    // the recompiled program nests deeply: 16 MB of stack on a thread of its own, on core 0 like the main thread
    if (R_FAILED(threadCreate(&g_guest_thread, [](void*) { host_exit(lk_main(g_img, g_imglen, g_cmd)); },
                              nullptr, nullptr, 16u << 20, 0x2C, 0)) ||
        R_FAILED(threadStart(&g_guest_thread)))
    {
        lk_log("[switch] cannot start the program thread");
        end_app(4);
    }
    waitSingle(waiterForUEvent(&g_exit_event), -1);
    lk_log("[switch] quit (%d): %s", g_exit_code,
           appletGetAppletType() == AppletType_Application ? "the app's process ends (application)" : "back to the homebrew menu (applet mode)");
    end_app(g_exit_code);
}
