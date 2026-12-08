// The title's Direct3D 8 calls drawn with Vulkan: macOS (KosmicKrisp or MoltenVK, on Metal) and other systems with a
// Vulkan driver. The console path of d3d11.cpp, function for function where it can be, with what does not depend on
// the API shared through d3d_common (its D3D12 enums mapped to Vulkan's here), so a fix in one carries to the other.
// Vulkan 1.3 or later: dynamic rendering, push descriptors, extended dynamic state. Recording is immediate, as a
// D3D11 context: one command buffer a frame, submitted at the present (or earlier when the CPU must wait for the GPU).
// Not here yet: MSAA, SMAA, the settings window, point sprites and lines as wide as a console pixel (D3D11 and 12 use
// geometry shaders, which Metal has not), visibility counts (a report says every test passed), replacement pictures,
// cube faces drawn on the GPU.
#include <vulkan/vulkan.h>
#define VMA_STATIC_VULKAN_FUNCTIONS 1
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 0
#define VMA_IMPLEMENTATION
#include <vma/vk_mem_alloc.h>

#include <SDL3/SDL.h>
#include <imgui.h>
#include <backends/imgui_impl_vulkan.h>
#include <SDL3/SDL_metal.h>
#ifdef __APPLE__
#include <vulkan/vulkan_metal.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <regex>
#include <unordered_map>
#include <unordered_set>

#include "app/app.h"
#include "core/diag.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "gpu/d3d_common.h"
#include "gpu/shaders.h"
#include "gpu/texture.h"
#include "gpu/vertex.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace gpu {

bool HlslToSpirv(const std::string& src, const char* entry, const char* profile, std::vector<uint32_t>& out,
                 std::string& error);  // platform/sdl/hlsl_spirv.cpp

namespace {

constexpr uint32_t kFrames = 2;                // frames in flight
constexpr uint64_t kStaleFrames = 8;           // frames a target may go unused and still be read back
constexpr uint32_t kStaleReadMax = 1 << 20;    // a long unused target read back if unchanged: up to this size
constexpr VkDeviceSize kRingSize = 96u << 20;  // a frame's vertices, indices, constants and uploads
constexpr VkFormat kBgra = VK_FORMAT_B8G8R8A8_UNORM;
// descriptor bindings, as hlsl_spirv.cpp shifts the registers: b0 b1, t0 to t3, s0 to s3
constexpr uint32_t kBindB = 0, kBindT = 8, kBindS = 16;

// ---- D3D12's numbers (d3d_common) as Vulkan's

VkBlendFactor VkBlend(D3D12_BLEND b) {
    switch (b) {
        case D3D12_BLEND_ZERO: return VK_BLEND_FACTOR_ZERO;
        case D3D12_BLEND_ONE: return VK_BLEND_FACTOR_ONE;
        case D3D12_BLEND_SRC_COLOR: return VK_BLEND_FACTOR_SRC_COLOR;
        case D3D12_BLEND_INV_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case D3D12_BLEND_SRC_ALPHA: return VK_BLEND_FACTOR_SRC_ALPHA;
        case D3D12_BLEND_INV_SRC_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case D3D12_BLEND_DEST_ALPHA: return VK_BLEND_FACTOR_DST_ALPHA;
        case D3D12_BLEND_INV_DEST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case D3D12_BLEND_DEST_COLOR: return VK_BLEND_FACTOR_DST_COLOR;
        case D3D12_BLEND_INV_DEST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case D3D12_BLEND_SRC_ALPHA_SAT: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case D3D12_BLEND_BLEND_FACTOR: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case D3D12_BLEND_INV_BLEND_FACTOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        default: return VK_BLEND_FACTOR_ONE;
    }
}
// the same order in both, D3D's from 1
VkBlendOp VkBlendOpOf(D3D12_BLEND_OP o) { return VkBlendOp(std::clamp(int(o) - 1, 0, 4)); }
VkCompareOp VkCmp(D3D12_COMPARISON_FUNC f) { return VkCompareOp(std::clamp(int(f) - 1, 0, 7)); }
VkStencilOp VkStencil(D3D12_STENCIL_OP o) { return VkStencilOp(std::clamp(int(o) - 1, 0, 7)); }

VkSamplerAddressMode VkAddress(D3D12_TEXTURE_ADDRESS_MODE m) {
    switch (m) {
        case D3D12_TEXTURE_ADDRESS_MODE_MIRROR: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case D3D12_TEXTURE_ADDRESS_MODE_CLAMP: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case D3D12_TEXTURE_ADDRESS_MODE_BORDER: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        case D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
        default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

VkFormat VkFormatOf(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case DXGI_FORMAT_R32G32B32_FLOAT: return VK_FORMAT_R32G32B32_SFLOAT;
        case DXGI_FORMAT_R16G16B16A16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
        case DXGI_FORMAT_R16G16B16A16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
        case DXGI_FORMAT_R32G32_FLOAT: return VK_FORMAT_R32G32_SFLOAT;
        case DXGI_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R16G16_SNORM: return VK_FORMAT_R16G16_SNORM;
        case DXGI_FORMAT_R16G16_SINT: return VK_FORMAT_R16G16_SINT;
        case DXGI_FORMAT_R32_FLOAT: return VK_FORMAT_R32_SFLOAT;
        case DXGI_FORMAT_R32_UINT: return VK_FORMAT_R32_UINT;
        case DXGI_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_UNORM;
        case DXGI_FORMAT_R16_SNORM: return VK_FORMAT_R16_SNORM;
        case DXGI_FORMAT_R16_SINT: return VK_FORMAT_R16_SINT;
        case DXGI_FORMAT_R8_UNORM: return VK_FORMAT_R8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_BC1_UNORM: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case DXGI_FORMAT_BC2_UNORM: return VK_FORMAT_BC2_UNORM_BLOCK;
        case DXGI_FORMAT_BC3_UNORM: return VK_FORMAT_BC3_UNORM_BLOCK;
        default: return VK_FORMAT_UNDEFINED;
    }
}

// bytes per block of a compressed host format, 0 for the 4 byte texel formats
uint32_t BlockBytes(VkFormat f) {
    switch (f) {
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return 8;
        case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC3_UNORM_BLOCK: return 16;
        default: return 0;
    }
}

// ---- d3d11.cpp's helpers, the same

// a full screen triangle that writes a colour or a depth, for clears of part of a target
const char* kClearHlsl = R"(
cbuffer B : register(b1) { float4 colour; float4 depth; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 pscolour(float4 p : SV_Position) : SV_Target { return colour; }
float psdepth(float4 p : SV_Position) : SV_Depth { return depth.x; }
)";

struct Img;
struct Target;

bool Changed(const Target& t);
bool LatchCpuWrite(Target& t);
std::vector<uint8_t> LatchCpuChanges(Target& t);

uint64_t TargetMapKey(uint32_t data, bool depth) { return uint64_t(data) << 1 | (depth ? 1 : 0); }
constexpr int kKeyWidthShift = 34;
constexpr int kKeyHeightShift = 48;

// a Vulkan image with its memory, views and the layout it was last left in
struct Img {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    VkImageView view = VK_NULL_HANDLE;     // all aspects (attachments), or the sampled view of a colour image
    VkImageView sampled = VK_NULL_HANDLE;  // a depth image's depth aspect, sampled
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0, d = 1, levels = 1, layers = 1;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool depth = false;
    VkImageView Sampled() const { return sampled ? sampled : view; }
    explicit operator bool() const { return image != VK_NULL_HANDLE; }
};

// a console surface drawn into (d3d11.cpp's)
struct Target {
    Img img;
    Img fb;  // copy read by draws that sample the target they render to
    // MSAA: a multisampled twin that draws go to, resolved into img before anything reads img (d3d11.cpp's)
    Img ms;
    bool ms_dirty = false;  // the twin has pixels img has not
    bool ms_stale = false;  // img has pixels the twin has not
    bool depth = false;
    uint32_t gw = 0, gh = 0, w = 0, h = 0;
    uint32_t data = 0, bytes = 0;
    uint64_t epoch = 0, sig = 0;
    uint32_t lock_checks = 0;
    bool drawn = false;
    bool linear32 = true;
    bool swizzled32 = false;
    std::vector<uint8_t> read;
};

// a texture from guest memory
struct Tex {
    Img img;
    TextureDesc d;
    uint32_t levels = 1;
    uint64_t sig = 0;
    uint64_t frame = 0;
    uint64_t palette = 0;
};

// a draw's four texture stages
struct DrawTextures {
    TexInfo info[4];
    VkImageView view[4] = {};
    uint32_t levels[4] = {1, 1, 1, 1};
    bool replaced[4] = {};
    StageReads reads;
};

struct BlitOptions {
    bool gamma = false;
    bool alpha = false;
    uint32_t taps = 1;
    bool over = false;
    bool final = false;
    float mul = 1;
};

bool Changed(const Target& t) {
    if (t.drawn || t.read.empty()) return false;
    uint32_t row = t.gw * 4;
    uint32_t pitch = GuestPitch(t.gw);
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++) {
        if (std::memcmp(p + size_t(y) * pitch, &t.read[size_t(y) * row], row)) return true;
    }
    return false;
}

bool LatchCpuWrite(Target& t) {
    constexpr uint32_t kLockChecks = 16;
    uint64_t e = DirtyEpoch(t.data);
    if (e <= t.epoch) return false;
    uint64_t sig = SurfaceSig(t.data, t.bytes);
    if (sig == t.sig && !Changed(t)) {
        if (++t.lock_checks >= kLockChecks) t.epoch = e, t.lock_checks = 0;
        return false;
    }
    t.epoch = e, t.lock_checks = 0;
    t.sig = sig;
    return true;
}

std::vector<uint8_t> LatchCpuChanges(Target& t) {
    std::vector<uint8_t> px(t.read.size(), 0);
    uint32_t guest_pitch = GuestPitch(t.gw);
    const uint8_t* guest = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++) {
        for (uint32_t x = 0; x < t.gw; x++) {
            const uint8_t* c = guest + size_t(y) * guest_pitch + x * 4;
            size_t i = (size_t(y) * t.gw + x) * 4;
            if (!std::memcmp(c, &t.read[i], 4)) continue;
            std::memcpy(&t.read[i], c, 4);
            std::memcpy(&px[i], c, 3);
            px[i + 3] = 255;
        }
    }
    return px;
}

// a P8 texture is decoded with the stage's palette (d3d11.cpp's)
struct StagePalette {
    uint32_t colours[256] = {};
    uint32_t va = 0;
    uint64_t hash = 0;
};

void ReadStagePalette(const State& s, int stage, const TextureDesc& d, StagePalette& palette) {
    constexpr uint32_t kFmtP8 = 0x0B;
    constexpr uint32_t kPaletteCommon = 0;
    constexpr uint32_t kPaletteData = 4;
    constexpr uint32_t kPaletteSizeShift = 30;
    if (d.format != kFmtP8 || !s.palettes[size_t(stage)]) return;
    uint32_t header = s.palettes[size_t(stage)];
    palette.va = mem::VirtualFromPhysical(kernel::R32(header + kPaletteData));
    uint32_t size_code = kernel::R32(header + kPaletteCommon) >> kPaletteSizeShift;
    size_t bytes = (std::size(palette.colours) >> size_code) * sizeof(uint32_t);
    std::memcpy(palette.colours, kernel::HostPtr(palette.va), bytes);
    palette.hash = Hash(palette.colours, sizeof(palette.colours));
}

bool SameTexture(const Tex& tx, const TextureDesc& d) {
    return tx.img && tx.d.format == d.format && tx.d.width == d.width && tx.d.height == d.height &&
           tx.d.depth == d.depth && tx.d.levels == d.levels && tx.d.cube == d.cube && tx.d.pitch == d.pitch;
}

namespace pass_entry {
// what each full screen pass's module hash was compiled with, for its pipeline
std::unordered_map<uint64_t, std::string> names;
}

// the pipelines of the full screen passes and the draws, by what makes them differ
struct PassKey {
    uint64_t vs = 0, ps = 0;
    uint32_t blend = 0;  // 0 opaque, 1 premultiplied over, 2 + mask: a clear of those channels
    uint32_t depth = 0;  // 0 none, 1 always written, 2 always written with stencil replaced
    uint32_t samples = 1;
    VkFormat colour = VK_FORMAT_UNDEFINED, ds = VK_FORMAT_UNDEFINED;
};

struct DrawPipelineKey {
    PsoKey k;
    uint32_t topology;
    uint32_t bindings;  // vertex buffers read
    VkFormat colour, ds;
};

class VulkanBackend final : public Backend {
public:
    ~VulkanBackend() override;
    bool Init(uint32_t width, uint32_t height) override;
    void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
               uint32_t stencil) override;
    void Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) override;
    void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects, uint32_t dst_points) override;
    void Present(const Surface& front) override;
    void Sync(uint32_t data, uint32_t size) override;
    // a no-wait lock: read back at once here (the D3D renderers hand a copy a frame or two old)
    void SyncLate(uint32_t data) override {
        static bool told = false;
        if (!told) told = true, LOGR("vulkan: no-wait read-backs are read at once (%08X)", data);
        Sync(data, 0);
    }
    void Flush() override {}
    void SetGamma(const uint8_t* ramp) override {
        std::memcpy(ramp_, ramp, sizeof(ramp_));
        ramp_dirty_ = true;
    }
    // no visibility counts yet: every test reads as passed (lens flares show through what hides them)
    void GetReport(uint32_t report) override {
        static bool told = false;  // none in Fight Night Round 2: said once, for a title that has them
        if (!told) told = true, LOGR("vulkan: visibility tests are not counted yet: every test passes");
        constexpr uint32_t kTime = 0, kTimeHigh = 4, kCount = 8, kStatus = 12;
        kernel::W32(report + kTime, uint32_t(presents_));
        kernel::W32(report + kTimeHigh, 0);
        kernel::W32(report + kCount, 100000);
        std::atomic_thread_fence(std::memory_order_release);
        kernel::W32(report + kStatus, 0);
    }

private:
    struct Frame {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkSemaphore acquired = VK_NULL_HANDLE;
        VkBuffer ring = VK_NULL_HANDLE;
        VmaAllocation ring_alloc = nullptr;
        uint8_t* ring_ptr = nullptr;
        VkDeviceSize used = 0;
        std::vector<Img> garbage;
        std::vector<std::pair<VkBuffer, VmaAllocation>> buffers;
        bool submitted = false;
    };

    // Init
    bool CreateInstance();
    bool PickDevice();
    bool CreateDevice();
    bool CreateSwapchain();
    void DestroySwapchain();
    bool CreateFixed();
    // frames and submission
    Frame& F() { return frames_[frame_]; }
    void BeginCommands();
    void SubmitAndWait();  // the CPU waits for everything recorded so far
    VkDeviceSize Ring(VkDeviceSize bytes, VkDeviceSize align, uint8_t*& ptr);
    void Release(Img& i) {
        if (i) F().garbage.push_back(i);
        i = Img{};
    }
    void Free(Img& i);
    // images
    bool CreateImage(Img& i, VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage, uint32_t levels = 1,
                     uint32_t layers = 1, uint32_t depth = 1, bool cube = false,
                     VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT);
    void Transition(Img& i, VkImageLayout to);
    void UploadImage(Img& i, uint32_t level, uint32_t layer, const void* p, uint32_t row_bytes, uint32_t rows,
                     uint32_t w, uint32_t h, uint32_t d = 1);
    // rendering
    void BeginRender(Img* colour, Img* ds, uint32_t w, uint32_t h);
    void EndRender();
    bool rendering_ = false;
    Img* render_colour_ = nullptr;
    Img* render_ds_ = nullptr;
    // Present's steps
    void InitUi();
    void RenderUi();
    VkDescriptorPool ui_pool_ = VK_NULL_HANDLE;
    bool ui_ = false;
    std::chrono::steady_clock::time_point ui_t_ = std::chrono::steady_clock::now();
    double fps_ = 0;
    uint64_t fps_n_ = 0;
    std::chrono::steady_clock::time_point fps_t_ = std::chrono::steady_clock::now();
    void ResizeSwap();
    void UploadGammaRamp();
    void BlitFrame(VkImageView frame);
    VkImageView SmaaFrame(Target& t);  // Settings::smaa: the frame through SMAA's passes, null when it cannot
    Img smaa_[3], smaa_area_, smaa_search_;
    bool smaa_failed_ = false;
    void ApplySettings();
    void RescaleTargets();
    void FollowShape(const State& s);
    float DrawnAspect() const { return shape_by_draws_ ? aspect_ : app::FrameAspect(); }
    bool shape_by_draws_ = false;
    // targets
    uint64_t SizedTargetKey(uint32_t data, bool depth, uint32_t gw, uint32_t gh) const;
    Target* FindTarget(const Surface& s, bool depth);
    Target* EnsureTarget(const Surface& s, bool depth, uint32_t gw = 0, uint32_t gh = 0);
    Target* DepthTarget(const State& s);
    bool CreateTarget(Target& t);
    void ReleaseTarget(std::unordered_map<uint64_t, Target>::iterator it);
    bool TargetStale(uint32_t data) const;
    bool BindTargets(const State& s);
    void Unbind() {
        bound_rt_ = bound_ds_ = nullptr;
        bound_ms_ = false;
    }
    // MSAA twins (msaa_ samples): colour targets at least half the console's screen, and the depth drawn with them
    bool MsEligible(const Target& t) const { return msaa_ > 1 && (t.depth || (t.gw >= 320 && t.gh >= 240)); }
    bool EnsureMs(Target& t);
    void Settle(Target& t);   // the twin's pixels into img
    void Refresh(Target& t);  // img's pixels into the twin
    void Wrote(Target& t) {   // img written by other than a draw: the twin is behind
        if (t.ms) t.ms_stale = true, t.ms_dirty = false;
    }
    void DropMs(Target& t);
    bool bound_ms_ = false;
    uint32_t msaa_ = 1;
    void UploadTarget(Target& t, const Surface& s);
    bool Shrink(Target& t, uint32_t w, uint32_t h, Img& out);
    bool ReadBack(Img& src, uint32_t w, uint32_t h, std::vector<uint8_t>& out);
    // full screen passes
    VkShaderModule Module(const std::string& src, const char* entry, const char* profile, uint64_t& hash);
    VkPipeline PassPipeline(const PassKey& k);
    void FullScreen(uint64_t vs, uint64_t ps, const float* cb, uint32_t cb_floats, const VkImageView* views, uint32_t n,
                    uint32_t blend, uint32_t depth, uint32_t stencil_ref = 0);
    void SetViewport(float x, float y, float w, float h);
    void SetScissor(int32_t x0, int32_t y0, int32_t x1, int32_t y1);
    void Blit(VkImageView src, const float uvrect[4], const BlitOptions& o);
    void PassTarget(Img* colour, Img* ds, uint32_t w, uint32_t h);
    bool DepthCopy(const State& s);
    void ClearRects(Target& t, const std::vector<VkRect2D>& rs, uint32_t flags, const float colour[4], float z,
                    uint32_t stencil);
    void CopyByDraw(Target& src_t, Target& dst_t, uint32_t count, uint32_t src_rects, uint32_t dst_points);
    void CopyByRegion(Target& src_t, Target& dst_t, uint32_t count, uint32_t src_rects, uint32_t dst_points);
    // a draw's steps
    void EnsureVertexShader(const State& s, const Assembled& a, DrawShaders& sh);
    VkImageView BindTexture(const State& s, int stage, DrawTextures& stages);
    VkImageView BindTargetTexture(const State& s, int stage, const TextureDesc& d, Target& t, DrawTextures& stages);
    VkImageView BindGuestTexture(const State& s, int stage, const TextureDesc& d, const FormatInfo& fi,
                                 DrawTextures& stages);
    VkImageView BindReplacement(const Replacement& r, const TextureDesc& d, uint32_t& levels);
    bool CreateTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi);
    void UploadTexture(Tex& tx, const TextureDesc& d, const uint8_t* p, const uint32_t* colours);
    void EnsurePixelShader(const PixelKey& pk, DrawShaders& sh);
    VkPipeline DrawPipeline(const DrawPipelineKey& key, uint64_t vs, uint64_t ps);
    VkSampler Sampler(const D3D12_SAMPLER_DESC& sd);
    void PushDescriptors(VkDescriptorBufferInfo b0, VkDescriptorBufferInfo b1, const VkImageView* views,
                         const VkSampler* samplers, const TexInfo* info);
    void SetViewportScissor(const State& s, uint32_t gw, const DrawConstants& dc);
    void DrawGeometry(const Assembled& a);

    // Vulkan
    VkInstance instance_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkPhysicalDevice gpu_ = VK_NULL_HANDLE;
    VkDevice dev_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    uint32_t family_ = 0;
    VmaAllocator vma_ = nullptr;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    SDL_MetalView metal_view_ = nullptr;
    PFN_vkCmdPushDescriptorSetKHR push_ = nullptr;
    VkPhysicalDeviceProperties props_{};
    VkFormat ds_fmt_ = VK_FORMAT_D32_SFLOAT_S8_UINT;
    bool mirror_once_ = false, aniso_ok_ = false, wire_ok_ = false;
    // the swap chain
    VkSwapchainKHR swap_ = VK_NULL_HANDLE;
    std::vector<VkImage> swap_images_;
    std::vector<Img> swap_imgs_;  // their views and layouts
    std::vector<VkSemaphore> presented_;  // per swap chain image: the frame drawn, ready to show
    uint32_t bb_w_ = 0, bb_h_ = 0;
    bool swap_stale_ = false;
    Frame frames_[kFrames];
    uint32_t frame_ = 0;
    // fixed objects
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkSampler pass_samplers_[2] = {};  // linear, point; clamp
    Img dummy_2d_, dummy_cube_, dummy_3d_, lut_;
    std::unordered_map<uint64_t, VkShaderModule> modules_;
    std::unordered_map<uint64_t, uint64_t> shader_src_;
    std::unordered_map<uint64_t, VkPipeline> pipelines_;
    std::unordered_map<uint64_t, VkSampler> samplers_;
    std::unordered_map<uint64_t, Target> targets_;
    std::unordered_map<uint32_t, uint64_t> target_used_;
    std::unordered_map<uint64_t, Tex> textures_;
    std::unordered_map<uint32_t, uint32_t> reloads_;
    VkPipeline bound_pipeline_ = VK_NULL_HANDLE;
    Assembled asm_;
    bool draw_2d_ = false;
    Target* bound_rt_ = nullptr;
    Target* bound_ds_ = nullptr;
    Target* draw_rt_ = nullptr;
    Target* draw_ds_ = nullptr;
    uint32_t guest_w_ = 640, guest_h_ = 480;
    float scale_ = 1;
    float aspect_ = 0;
    uint8_t ramp_[768] = {};
    bool ramp_dirty_ = false;
    bool gamma_ = false;
    uint64_t presents_ = 0;
};

// ---- device, swap chain, fixed objects

#define VK_CHECK(x, what)                                       \
    do {                                                        \
        if (VkResult r_ = (x); r_ != VK_SUCCESS) {              \
            LOGE("vulkan: %s failed (%d)", what, int(r_));      \
            return false;                                       \
        }                                                       \
    } while (0)

VulkanBackend::~VulkanBackend() {
    if (!dev_) return;
    vkDeviceWaitIdle(dev_);
    if (ui_) ImGui_ImplVulkan_Shutdown();
    if (ui_pool_) vkDestroyDescriptorPool(dev_, ui_pool_, nullptr);
    for (auto& f : frames_) {
        for (Img& i : f.garbage) Free(i);
        for (auto& [b, a] : f.buffers) vmaDestroyBuffer(vma_, b, a);
        if (f.ring) vmaDestroyBuffer(vma_, f.ring, f.ring_alloc);
        vkDestroyFence(dev_, f.fence, nullptr);
        vkDestroySemaphore(dev_, f.acquired, nullptr);
    }
    for (auto& [k, t] : targets_) Free(t.img), Free(t.fb);
    for (auto& [k, t] : textures_) Free(t.img);
    for (Img* i : {&dummy_2d_, &dummy_cube_, &dummy_3d_, &lut_, &smaa_area_, &smaa_search_, &smaa_[0], &smaa_[1], &smaa_[2]}) Free(*i);
    for (auto& [k, p] : pipelines_) vkDestroyPipeline(dev_, p, nullptr);
    for (auto& [k, m] : modules_) vkDestroyShaderModule(dev_, m, nullptr);
    for (auto& [k, s] : samplers_) vkDestroySampler(dev_, s, nullptr);
    for (VkSampler s : pass_samplers_) vkDestroySampler(dev_, s, nullptr);
    DestroySwapchain();
    vkDestroyPipelineLayout(dev_, layout_, nullptr);
    vkDestroyDescriptorSetLayout(dev_, set_layout_, nullptr);
    vkDestroyCommandPool(dev_, pool_, nullptr);
    vmaDestroyAllocator(vma_);
    vkDestroyDevice(dev_, nullptr);
    vkDestroySurfaceKHR(instance_, surface_, nullptr);
    vkDestroyInstance(instance_, nullptr);
    if (metal_view_) SDL_Metal_DestroyView(metal_view_);
}

bool VulkanBackend::Init(uint32_t width, uint32_t height) {
    guest_w_ = width;
    guest_h_ = height;
    aspect_ = app::FrameAspect();
    scale_ = app::RenderScale(guest_h_);
    if (!CreateInstance() || !PickDevice() || !CreateDevice() || !CreateSwapchain() || !CreateFixed()) return false;
    BeginCommands();
    InitUi();
    LOGR("vulkan: drawing renderer, %ux%u guest, %ux%u window, render scale %.3f", width, height, bb_w_, bb_h_, scale_);
    return true;
}

bool VulkanBackend::CreateInstance() {
    uint32_t n = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> have(n);
    vkEnumerateInstanceExtensionProperties(nullptr, &n, have.data());
    auto has = [&](const char* e) {
        return std::any_of(have.begin(), have.end(), [&](const VkExtensionProperties& p) { return !std::strcmp(p.extensionName, e); });
    };
    std::vector<const char*> ext = {VK_KHR_SURFACE_EXTENSION_NAME};
#ifdef __APPLE__
    ext.push_back(VK_EXT_METAL_SURFACE_EXTENSION_NAME);
#endif
    VkInstanceCreateFlags flags = 0;
    if (has(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        ext.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
    std::vector<const char*> layers;
    if (const char* e = std::getenv("XBE_VK_VALIDATION"); e && *e == '1') layers.push_back("VK_LAYER_KHRONOS_validation");
    std::string title(app::kGame.log);
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, title.c_str(), 1, "XboxXBERecomp", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.flags = flags;
    ci.pApplicationInfo = &ai;
    ci.enabledExtensionCount = uint32_t(ext.size());
    ci.ppEnabledExtensionNames = ext.data();
    ci.enabledLayerCount = uint32_t(layers.size());
    ci.ppEnabledLayerNames = layers.data();
    VK_CHECK(vkCreateInstance(&ci, nullptr, &instance_), "vkCreateInstance");
#ifdef __APPLE__
    metal_view_ = SDL_Metal_CreateView(static_cast<SDL_Window*>(app::Window()));
    VkMetalSurfaceCreateInfoEXT si{VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT};
    si.pLayer = metal_view_ ? SDL_Metal_GetLayer(metal_view_) : nullptr;
    if (!si.pLayer) {
        LOGE("vulkan: no Metal layer for the window: %s", SDL_GetError());
        return false;
    }
    VK_CHECK(vkCreateMetalSurfaceEXT(instance_, &si, nullptr, &surface_), "vkCreateMetalSurfaceEXT");
#endif
    return true;
}

// KosmicKrisp first (Khronos' recommended driver on Apple silicon), then MoltenVK, then anything; XBE_VK_DRIVER names
// one (part of the driver's name, such as moltenvk)
bool VulkanBackend::PickDevice() {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(instance_, &n, nullptr);
    std::vector<VkPhysicalDevice> gpus(n);
    vkEnumeratePhysicalDevices(instance_, &n, gpus.data());
    const char* want = std::getenv("XBE_VK_DRIVER");
    int best = -1;
    for (VkPhysicalDevice g : gpus) {
        VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drv};
        vkGetPhysicalDeviceProperties2(g, &p);
        std::string name = drv.driverName;
        std::transform(name.begin(), name.end(), name.begin(), [](char c) { return char(std::tolower(c)); });
        int score = p.properties.apiVersion >= VK_API_VERSION_1_3 ? 1 : -100;
        if (drv.driverID == VK_DRIVER_ID_MESA_KOSMICKRISP) score += 3;
        else if (drv.driverID == VK_DRIVER_ID_MOLTENVK) score += 2;
        if (want && *want && name.find(want) != std::string::npos) score += 10;
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(g, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(g, &qn, qs.data());
        int fam = -1;
        for (uint32_t i = 0; i < qn && fam < 0; i++) {
            VkBool32 present = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(g, i, surface_, &present);
            if ((qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) fam = int(i);
        }
        LOGR("Vulkan device: %s, %s %s, Vulkan %u.%u%s", p.properties.deviceName, drv.driverName, drv.driverInfo,
             VK_API_VERSION_MAJOR(p.properties.apiVersion), VK_API_VERSION_MINOR(p.properties.apiVersion),
             fam < 0 ? " (cannot show in the window)" : "");
        if (fam >= 0 && score > best) {
            best = score;
            gpu_ = g;
            family_ = uint32_t(fam);
        }
    }
    if (!gpu_ || best < 0) {
        LOGE("vulkan: no Vulkan 1.3 device that can draw into the window");
        return false;
    }
    vkGetPhysicalDeviceProperties(gpu_, &props_);
    return true;
}

bool VulkanBackend::CreateDevice() {
    uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> have(n);
    vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &n, have.data());
    auto has = [&](const char* e) {
        return std::any_of(have.begin(), have.end(), [&](const VkExtensionProperties& p) { return !std::strcmp(p.extensionName, e); });
    };
    std::vector<const char*> ext = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    if (has("VK_KHR_portability_subset")) ext.push_back("VK_KHR_portability_subset");
    bool push = has(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    if (push) ext.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);

    VkPhysicalDeviceFeatures have_f{};
    vkGetPhysicalDeviceFeatures(gpu_, &have_f);
    VkPhysicalDeviceVulkan12Features have12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 have2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &have12};
    vkGetPhysicalDeviceFeatures2(gpu_, &have2);
    VkPhysicalDeviceFeatures f{};
    f.samplerAnisotropy = aniso_ok_ = have_f.samplerAnisotropy;
    f.textureCompressionBC = have_f.textureCompressionBC;
    f.shaderClipDistance = have_f.shaderClipDistance;
    f.fillModeNonSolid = wire_ok_ = have_f.fillModeNonSolid;
    f.depthBiasClamp = have_f.depthBiasClamp;
    f.depthClamp = have_f.depthClamp;
    if (!have_f.textureCompressionBC) LOGW("vulkan: no BC (DXT) textures on this device");
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.samplerMirrorClampToEdge = mirror_once_ = have12.samplerMirrorClampToEdge;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &f12};
    f13.dynamicRendering = VK_TRUE;
    f13.synchronization2 = VK_TRUE;
    f13.maintenance4 = VK_TRUE;
    VkPhysicalDeviceFeatures2 want{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13, f};
    float prio = 1;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, family_, 1, &prio};
    VkDeviceCreateInfo ci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &want};
    ci.queueCreateInfoCount = 1;
    ci.pQueueCreateInfos = &qi;
    ci.enabledExtensionCount = uint32_t(ext.size());
    ci.ppEnabledExtensionNames = ext.data();
    VK_CHECK(vkCreateDevice(gpu_, &ci, nullptr, &dev_), "vkCreateDevice");
    vkGetDeviceQueue(dev_, family_, 0, &queue_);
    push_ = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(vkGetDeviceProcAddr(dev_, "vkCmdPushDescriptorSetKHR"));
    if (!push_) push_ = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(vkGetDeviceProcAddr(dev_, "vkCmdPushDescriptorSet"));
    if (!push_) {
        LOGE("vulkan: the device has no push descriptors");
        return false;
    }
    VmaAllocatorCreateInfo ai{};
    ai.physicalDevice = gpu_;
    ai.device = dev_;
    ai.instance = instance_;
    ai.vulkanApiVersion = VK_API_VERSION_1_3;
    VK_CHECK(vmaCreateAllocator(&ai, &vma_), "vmaCreateAllocator");
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                               VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family_};
    VK_CHECK(vkCreateCommandPool(dev_, &pi, nullptr, &pool_), "vkCreateCommandPool");
    // a depth and stencil format to draw into and sample: Apple GPUs have no D24S8
    for (VkFormat fmt : {VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT}) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(gpu_, fmt, &fp);
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        if ((fp.optimalTilingFeatures & need) == need) {
            ds_fmt_ = fmt;
            break;
        }
    }
    return true;
}

bool VulkanBackend::CreateSwapchain() {
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu_, surface_, &caps);
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(static_cast<SDL_Window*>(app::Window()), &pw, &ph);
    VkExtent2D ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : VkExtent2D{uint32_t(pw), uint32_t(ph)};
    ext.width = std::max(1u, ext.width);
    ext.height = std::max(1u, ext.height);
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(gpu_, surface_, &n, nullptr);
    std::vector<VkPresentModeKHR> modes(n);
    vkGetPhysicalDeviceSurfacePresentModesKHR(gpu_, surface_, &n, modes.data());
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    if (!app::Get().vsync && std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_IMMEDIATE_KHR) != modes.end())
        mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = surface_;
    ci.minImageCount = std::clamp(3u, caps.minImageCount, caps.maxImageCount ? caps.maxImageCount : 3u);
    ci.imageFormat = kBgra;
    ci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    ci.imageExtent = ext;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = mode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = swap_;
    VkSwapchainKHR made = VK_NULL_HANDLE;
    VK_CHECK(vkCreateSwapchainKHR(dev_, &ci, nullptr, &made), "vkCreateSwapchainKHR");
    DestroySwapchain();
    swap_ = made;
    bb_w_ = ext.width;
    bb_h_ = ext.height;
    vkGetSwapchainImagesKHR(dev_, swap_, &n, nullptr);
    swap_images_.resize(n);
    vkGetSwapchainImagesKHR(dev_, swap_, &n, swap_images_.data());
    swap_imgs_.assign(n, Img{});
    presented_.assign(n, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < n; i++) {
        Img& im = swap_imgs_[i];
        im.image = swap_images_[i];
        im.fmt = kBgra;
        im.w = bb_w_;
        im.h = bb_h_;
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, im.image, VK_IMAGE_VIEW_TYPE_2D, kBgra};
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCreateImageView(dev_, &vi, nullptr, &im.view);
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vkCreateSemaphore(dev_, &si, nullptr, &presented_[i]);
    }
    swap_stale_ = false;
    LOGR("vulkan: swap chain %ux%u, %u images, %s", bb_w_, bb_h_, n, mode == VK_PRESENT_MODE_FIFO_KHR ? "vsync" : "no vsync");
    return true;
}

void VulkanBackend::DestroySwapchain() {
    if (!swap_) return;
    vkDeviceWaitIdle(dev_);
    for (Img& im : swap_imgs_) vkDestroyImageView(dev_, im.view, nullptr);
    for (VkSemaphore s : presented_) vkDestroySemaphore(dev_, s, nullptr);
    swap_imgs_.clear();
    presented_.clear();
    vkDestroySwapchainKHR(dev_, swap_, nullptr);
    swap_ = VK_NULL_HANDLE;
}

bool VulkanBackend::CreateFixed() {
    // one push descriptor set: b0 b1, t0 to t3, s0 to s3
    std::vector<VkDescriptorSetLayoutBinding> b;
    for (uint32_t i = 0; i < 2; i++)
        b.push_back({kBindB + i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr});
    for (uint32_t i = 0; i < 4; i++)
        b.push_back({kBindT + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr});
    for (uint32_t i = 0; i < 4; i++)
        b.push_back({kBindS + i, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr});
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr,
                                       VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, uint32_t(b.size()), b.data()};
    VK_CHECK(vkCreateDescriptorSetLayout(dev_, &li, nullptr, &set_layout_), "descriptor set layout");
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &set_layout_};
    VK_CHECK(vkCreatePipelineLayout(dev_, &pli, nullptr, &layout_), "pipeline layout");
    for (int i = 0; i < 2; i++) {
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = i == 0 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        si.mipmapMode = i == 0 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.maxLod = VK_LOD_CLAMP_NONE;
        VK_CHECK(vkCreateSampler(dev_, &si, nullptr, &pass_samplers_[i]), "sampler");
    }
    for (auto& f : frames_) {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool_,
                                       VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VK_CHECK(vkAllocateCommandBuffers(dev_, &ai, &f.cmd), "command buffer");
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VK_CHECK(vkCreateFence(dev_, &fi, nullptr, &f.fence), "fence");
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK_CHECK(vkCreateSemaphore(dev_, &si, nullptr, &f.acquired), "semaphore");
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = kRingSize;
        bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                   VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VmaAllocationCreateInfo aci{};
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        VmaAllocationInfo info{};
        VK_CHECK(vmaCreateBuffer(vma_, &bi, &aci, &f.ring, &f.ring_alloc, &info), "ring buffer");
        f.ring_ptr = static_cast<uint8_t*>(info.pMappedData);
    }
    // what an unbound stage samples: transparent black
    uint32_t zero[6] = {};
    const VkImageUsageFlags use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!CreateImage(dummy_2d_, kBgra, 1, 1, use) || !CreateImage(dummy_cube_, kBgra, 1, 1, use, 1, 6, 1, true) ||
        !CreateImage(dummy_3d_, kBgra, 1, 1, use, 1, 1, 2) || !CreateImage(lut_, kBgra, 256, 1, use))
        return false;
    BeginCommands();
    UploadImage(dummy_2d_, 0, 0, zero, 4, 1, 1, 1);
    for (uint32_t l = 0; l < 6; l++) UploadImage(dummy_cube_, 0, l, zero, 4, 1, 1, 1);
    UploadImage(dummy_3d_, 0, 0, zero, 4, 2, 1, 1, 2);
    for (Img* i : {&dummy_2d_, &dummy_cube_, &dummy_3d_}) Transition(*i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    // the gamma lookup starts as the identity
    for (int i = 0; i < 256; i++) ramp_[i] = ramp_[256 + i] = ramp_[512 + i] = uint8_t(i);
    UploadGammaRamp();
    SubmitAndWait();
    return true;
}

// ---- frames and submission

void VulkanBackend::BeginCommands() {
    Frame& f = F();
    vkResetCommandBuffer(f.cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(f.cmd, &bi);
    bound_pipeline_ = VK_NULL_HANDLE;
}

void VulkanBackend::SubmitAndWait() {
    EndRender();
    Frame& f = F();
    vkEndCommandBuffer(f.cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &f.cmd;
    vkQueueSubmit(queue_, 1, &si, f.fence);
    vkWaitForFences(dev_, 1, &f.fence, VK_TRUE, UINT64_MAX);
    vkResetFences(dev_, 1, &f.fence);
    // the GPU is done with this frame's ring and garbage
    f.used = 0;
    for (Img& i : f.garbage) Free(i);
    f.garbage.clear();
    for (auto& [b, a] : f.buffers) vmaDestroyBuffer(vma_, b, a);
    f.buffers.clear();
    BeginCommands();
}

VkDeviceSize VulkanBackend::Ring(VkDeviceSize bytes, VkDeviceSize align, uint8_t*& ptr) {
    Frame* f = &F();
    VkDeviceSize at = (f->used + align - 1) & ~(align - 1);
    if (at + bytes > kRingSize) {
        // full: the GPU catches up and the ring starts over
        SubmitAndWait();
        f = &F();
        at = 0;
    }
    f->used = at + bytes;
    ptr = f->ring_ptr + at;
    return at;
}

void VulkanBackend::Free(Img& i) {
    if (!i.image) return;
    if (i.view) vkDestroyImageView(dev_, i.view, nullptr);
    if (i.sampled) vkDestroyImageView(dev_, i.sampled, nullptr);
    vmaDestroyImage(vma_, i.image, i.alloc);
    i = Img{};
}

// ---- images

bool VulkanBackend::CreateImage(Img& i, VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage, uint32_t levels,
                                uint32_t layers, uint32_t depth, bool cube, VkSampleCountFlagBits samples) {
    i = Img{};
    i.fmt = fmt;
    i.w = w;
    i.h = h;
    i.d = depth;
    i.levels = levels;
    i.layers = layers;
    i.depth = fmt == VK_FORMAT_D32_SFLOAT_S8_UINT || fmt == VK_FORMAT_D24_UNORM_S8_UINT;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ci.imageType = depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = {w, h, depth};
    ci.mipLevels = levels;
    ci.arrayLayers = layers;
    ci.samples = samples;
    i.samples = samples;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO;
    if (vmaCreateImage(vma_, &ci, &ai, &i.image, &i.alloc, nullptr) != VK_SUCCESS) {
        i = Img{};
        return false;
    }
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, i.image,
                             depth > 1 ? VK_IMAGE_VIEW_TYPE_3D : cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D, fmt};
    VkImageAspectFlags aspect = i.depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange = {aspect, 0, levels, 0, layers};
    vkCreateImageView(dev_, &vi, nullptr, &i.view);
    if (i.depth) {
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        vkCreateImageView(dev_, &vi, nullptr, &i.sampled);
    }
    return true;
}

// a full barrier: correct for every use, and the game is small for today's GPUs
void VulkanBackend::Transition(Img& i, VkImageLayout to) {
    if (i.layout == to || !i.image) return;
    EndRender();
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = i.layout;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = i.image;
    b.subresourceRange = {i.depth ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
                                  : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT),
                          0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(F().cmd, &di);
    i.layout = to;
}

void VulkanBackend::UploadImage(Img& i, uint32_t level, uint32_t layer, const void* p, uint32_t row_bytes, uint32_t rows,
                                uint32_t w, uint32_t h, uint32_t d) {
    size_t bytes = size_t(row_bytes) * rows;
    uint8_t* dst;
    VkDeviceSize at = Ring(bytes, 16, dst);
    std::memcpy(dst, p, bytes);
    Transition(i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy c{};
    c.bufferOffset = at;
    uint32_t block = BlockBytes(i.fmt);
    c.bufferRowLength = block ? row_bytes / block * 4 : row_bytes / 4;
    c.bufferImageHeight = block ? (rows / std::max(1u, d)) * 4 : rows / std::max(1u, d);
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1};
    c.imageExtent = {w, h, d};
    vkCmdCopyBufferToImage(F().cmd, F().ring, i.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
}

// ---- rendering

void VulkanBackend::BeginRender(Img* colour, Img* ds, uint32_t w, uint32_t h) {
    if (rendering_ && render_colour_ == colour && render_ds_ == ds) return;
    EndRender();
    if (colour) Transition(*colour, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (ds) Transition(*ds, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    if (colour) {
        ca.imageView = colour->view;
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    if (ds) {
        da.imageView = ds->view;
        da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {w, h}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = colour ? 1 : 0;
    ri.pColorAttachments = colour ? &ca : nullptr;
    ri.pDepthAttachment = ds ? &da : nullptr;
    ri.pStencilAttachment = ds ? &da : nullptr;
    vkCmdBeginRendering(F().cmd, &ri);
    rendering_ = true;
    render_colour_ = colour;
    render_ds_ = ds;
}

void VulkanBackend::EndRender() {
    if (!rendering_) return;
    vkCmdEndRendering(F().cmd);
    rendering_ = false;
    render_colour_ = render_ds_ = nullptr;
}

// ---- targets

uint64_t VulkanBackend::SizedTargetKey(uint32_t data, bool depth, uint32_t gw, uint32_t gh) const {
    uint64_t key = TargetMapKey(data, depth);
    bool small_depth = depth && (gw != guest_w_ || gh != guest_h_);
    if (!small_depth) return key;
    return key | uint64_t(gw) << kKeyWidthShift | uint64_t(gh) << kKeyHeightShift;
}

Target* VulkanBackend::FindTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    uint32_t data = mem::VirtualFromPhysical(s.data);
    uint32_t gw, gh;
    SurfaceSize(s, gw, gh);
    auto it = targets_.find(SizedTargetKey(data, depth, gw, gh));
    if (it == targets_.end() || it->second.gw != gw || it->second.gh != gh) return nullptr;
    target_used_[data] = presents_;
    return &it->second;
}

bool VulkanBackend::CreateTarget(Target& t) {
    t.w = std::max(1u, uint32_t(std::lround(t.gw * scale_ * XStretch(aspect_, guest_h_, t.gw, t.gh))));
    t.h = std::max(1u, uint32_t(std::lround(t.gh * scale_)));
    const VkImageUsageFlags use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (t.depth) {
        if (!CreateImage(t.img, ds_fmt_, t.w, t.h, use | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) return false;
        Transition(t.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearDepthStencilValue v{1, 0};
        VkImageSubresourceRange r{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
        vkCmdClearDepthStencilImage(F().cmd, t.img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &r);
    } else {
        if (!CreateImage(t.img, kBgra, t.w, t.h, use | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) return false;
        Transition(t.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue v{};
        VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(F().cmd, t.img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &r);
    }
    return true;
}

void VulkanBackend::ReleaseTarget(std::unordered_map<uint64_t, Target>::iterator it) {
    if (bound_rt_ == &it->second || bound_ds_ == &it->second) Unbind();
    if (render_colour_ == &it->second.img || render_ds_ == &it->second.img) EndRender();
    if (render_colour_ == &it->second.ms || render_ds_ == &it->second.ms) EndRender();
    Release(it->second.img);
    Release(it->second.fb);
    Release(it->second.ms);
    targets_.erase(it);
}

Target* VulkanBackend::EnsureTarget(const Surface& s, bool depth, uint32_t gw, uint32_t gh) {
    if (!s.header) return nullptr;
    uint32_t data = mem::VirtualFromPhysical(s.data);
    uint32_t sw, sh;
    SurfaceSize(s, sw, sh);
    if (gw && gh) sw = gw, sh = gh;
    uint64_t key = SizedTargetKey(data, depth, sw, sh);
    target_used_[data] = presents_;
    auto it = targets_.find(key);
    if (it != targets_.end()) {
        if (it->second.gw == sw && it->second.gh == sh) return &it->second;
        ReleaseTarget(it);
    }
    Target t;
    t.depth = depth;
    t.gw = sw;
    t.gh = sh;
    if (!CreateTarget(t)) {
        LOG_FIRST(8, "vulkan: target %08X %ux%u could not be made", data, sw, sh);
        return nullptr;
    }
    t.data = data;
    TextureDesc d;
    t.linear32 = depth || (DescribeSurface(s, d) && d.linear && Format(d.format).bits == 32);
    t.swizzled32 = !depth && !t.linear32 && DescribeSurface(s, d) && Format(d.format).swizzled &&
                   !Format(d.format).compressed && Format(d.format).bits == 32;
    t.bytes = depth ? sw * sh * 4 : GuestPitch(sw) * sh;
    t.epoch = DirtyEpoch(data);
    t.sig = SurfaceSig(data, t.bytes);
    return &(targets_[key] = std::move(t));
}

Target* VulkanBackend::DepthTarget(const State& s) {
    uint32_t rw = 0, rh = 0, zw = 0, zh = 0;
    if (s.rt.header && s.zs.header) {
        SurfaceSize(s.rt, rw, rh);
        SurfaceSize(s.zs, zw, zh);
        if (rw <= zw && rh <= zh && (rw != zw || rh != zh)) return EnsureTarget(s.zs, true, rw, rh);
    }
    return EnsureTarget(s.zs, true);
}

bool VulkanBackend::TargetStale(uint32_t data) const {
    auto it = target_used_.find(data);
    uint64_t used = it == target_used_.end() ? 0 : it->second;
    return presents_ - used > kStaleFrames;
}

bool VulkanBackend::BindTargets(const State& s) {
    bool depth = (s.rs[kRsZEnable] || s.rs[kRsStencilEnable]) && !DepthOnlySampled(s);
    bool shared = s.rt.header && s.zs.header && s.rt.data == s.zs.data;
    bool colour = SimpleState(s, kMColorWriteEnable) != 0;
    Target* rt = shared && depth && !colour ? nullptr : EnsureTarget(s.rt, false);
    Target* ds = depth && !(shared && colour) ? DepthTarget(s) : nullptr;
    if (rt && ds && (rt->w != ds->w || rt->h != ds->h)) ds = nullptr;
    if (!rt && !ds) return false;
    if (rt && LatchCpuWrite(*rt)) {
        if (++reloads_[rt->data] <= 3)
            LOGR("vulkan: target %08X %ux%u reloaded from guest memory before drawing (frame %llu)", rt->data, rt->gw,
                 rt->gh, (unsigned long long)presents_);
        UploadTarget(*rt, s.rt);
    }
    // MSAA: an eligible colour target and its depth draw into their twins; otherwise into img, with the twins'
    // pixels settled into it first and the twins behind after
    bool ms = rt && MsEligible(*rt) && EnsureMs(*rt) && (!ds || EnsureMs(*ds));
    for (Target* t : {rt, ds}) {
        if (!t) continue;
        if (ms) {
            Refresh(*t);
            t->ms_dirty = true;
        } else {
            Settle(*t);
            Wrote(*t);
        }
        t->drawn = true;
    }
    bound_rt_ = rt;
    bound_ds_ = ds;
    bound_ms_ = ms;
    return true;
}

void VulkanBackend::UploadTarget(Target& t, const Surface& s) {
    TextureDesc d;
    if (!DescribeSurface(s, d) || Format(d.format).depth) return;
    std::vector<uint8_t> px;
    uint32_t pitch;
    bool over = !t.drawn && d.width == t.gw && d.height == t.gh && t.read.size() == size_t(t.gw) * t.gh * 4;
    if (over) {
        pitch = t.gw * 4;
        px = LatchCpuChanges(t);
    } else {
        DecodeLevel(d, 0, 0, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), nullptr, px, pitch);
    }
    if (px.size() < size_t(pitch) * d.height) px.resize(size_t(pitch) * d.height);
    Img tmp;
    if (!CreateImage(tmp, kBgra, d.width, d.height, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return;
    // rows as decoded: pitch is a whole number of texels
    UploadImage(tmp, 0, 0, px.data(), pitch, d.height, std::min(d.width, pitch / 4), d.height);
    Transition(tmp, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    Settle(t);
    Wrote(t);
    PassTarget(&t.img, nullptr, t.w, t.h);
    float uv[4] = {0, 0, 1, 1};
    Blit(tmp.view, uv, {.alpha = true, .over = over});
    Release(tmp);
    t.epoch = DirtyEpoch(t.data);
    t.sig = SurfaceSig(t.data, t.bytes);
}

bool VulkanBackend::Shrink(Target& t, uint32_t w, uint32_t h, Img& out) {
    if (!CreateImage(out, kBgra, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        return false;
    Settle(t);
    Transition(t.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    PassTarget(&out, nullptr, w, h);
    float uv[4] = {0, 0, 1, 1};
    Blit(t.img.view, uv, {.alpha = true});
    return true;
}

// a BGRA image to the CPU, rows packed; waits for the GPU
bool VulkanBackend::ReadBack(Img& src, uint32_t w, uint32_t h, std::vector<uint8_t>& out) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = VkDeviceSize(w) * h * 4;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo aci{};
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    VkBuffer buf;
    VmaAllocation alloc;
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(vma_, &bi, &aci, &buf, &alloc, &info) != VK_SUCCESS) return false;
    Transition(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy c{};
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(F().cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &c);
    SubmitAndWait();
    vmaInvalidateAllocation(vma_, alloc, 0, VK_WHOLE_SIZE);
    out.resize(size_t(w) * h * 4);
    std::memcpy(out.data(), info.pMappedData, out.size());
    vmaDestroyBuffer(vma_, buf, alloc);
    return true;
}

void VulkanBackend::Sync(uint32_t data, uint32_t) {
    auto it = targets_.find(TargetMapKey(data, false));
    if (it == targets_.end() || !it->second.drawn) return;
    if (TargetStale(data)) {
        if (it->second.bytes > kStaleReadMax || SurfaceSig(it->second.data, it->second.bytes) != it->second.sig) return;
    }
    Target& t = it->second;
    if (!t.linear32 && !t.swizzled32) {
        LOG_FIRST(8, "vulkan: read-back of %08X skipped, not a 32 bit surface", data);
        return;
    }
    std::vector<uint8_t> px;
    Img small;
    bool ok;
    if (t.w != t.gw || t.h != t.gh) {
        ok = Shrink(t, t.gw, t.gh, small) && ReadBack(small, t.gw, t.gh, px);
        Free(small);  // the read-back waited for the GPU
    } else {
        Settle(t);
        ok = ReadBack(t.img, t.gw, t.gh, px);
    }
    if (!ok) return;
    uint32_t pitch = GuestPitch(t.gw);
    uint8_t* guest = static_cast<uint8_t*>(kernel::HostPtr(data));
    if (t.swizzled32) {
        for (uint32_t y = 0; y < t.gh; y++)
            for (uint32_t x = 0; x < t.gw; x++)
                std::memcpy(guest + size_t(SwizzledOffset(x, y, t.gw, t.gh)) * 4, &px[(size_t(y) * t.gw + x) * 4], 4);
    } else {
        for (uint32_t y = 0; y < t.gh; y++) std::memcpy(guest + size_t(y) * pitch, &px[size_t(y) * t.gw * 4], t.gw * 4);
    }
    t.read = std::move(px);
    t.drawn = false;
    t.sig = SurfaceSig(t.data, t.bytes);
}

// ---- MSAA twins (d3d11.cpp's)

// t's twin, made on first need; false when it can't be (the target is drawn without MSAA)
bool VulkanBackend::EnsureMs(Target& t) {
    if (t.ms) return true;
    const VkSampleCountFlags have = t.depth ? props_.limits.framebufferDepthSampleCounts & props_.limits.sampledImageDepthSampleCounts
                                            : props_.limits.framebufferColorSampleCounts;
    if (!(have & msaa_)) return false;
    VkImageUsageFlags use = t.depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                                    : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!CreateImage(t.ms, t.depth ? ds_fmt_ : kBgra, t.w, t.h, use, 1, 1, 1, false, VkSampleCountFlagBits(msaa_))) {
        LOG_FIRST(4, "vulkan: MSAA twin of %08X %ux%u could not be made", t.data, t.w, t.h);
        return false;
    }
    t.ms_dirty = false;
    t.ms_stale = true;  // filled from img before its first draw
    LOG_FIRST(8, "vulkan: MSAA %ux twin for %s %08X %ux%u", msaa_, t.depth ? "depth" : "target", t.data, t.w, t.h);
    return true;
}

// colour by the hardware resolve; depth by a pass writing each pixel's first sample
void VulkanBackend::Settle(Target& t) {
    if (!t.ms || !t.ms_dirty) return;
    t.ms_dirty = false;
    if (!t.depth) {
        Transition(t.ms, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        Transition(t.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageResolve r{};
        r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.extent = {t.w, t.h, 1};
        vkCmdResolveImage(F().cmd, t.ms.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.img.image,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        return;
    }
    uint64_t vh, ph;
    if (!Module(kDepthResolveHlsl, "vs", "vs_5_0", vh) || !Module(kDepthResolveHlsl, "psmain", "ps_5_0", ph)) return;
    pass_entry::names[vh] = "vs";
    pass_entry::names[ph] = "psmain";
    Transition(t.ms, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    PassTarget(nullptr, &t.img, t.w, t.h);
    VkImageView v = t.ms.Sampled();
    FullScreen(vh, ph, nullptr, 0, &v, 1, 0, 1);
    EndRender();
}

void VulkanBackend::Refresh(Target& t) {
    if (!t.ms || !t.ms_stale) return;
    t.ms_stale = false;
    Transition(t.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!t.depth) {
        PassTarget(&t.ms, nullptr, t.w, t.h);
        float uv[4] = {0, 0, 1, 1};
        Blit(t.img.view, uv, {.alpha = true});
        EndRender();
        return;
    }
    uint64_t vh, ph;
    if (!Module(kDepthHlsl, "vs", "vs_5_0", vh) || !Module(kDepthHlsl, "psmain", "ps_5_0", ph)) return;
    pass_entry::names[vh] = "vs";
    pass_entry::names[ph] = "psmain";
    PassTarget(nullptr, &t.ms, t.w, t.h);
    VkImageView v = t.img.Sampled();
    FullScreen(vh, ph, nullptr, 0, &v, 1, 0, 1);
    EndRender();
}

// the twin goes, its pixels settled into img first
void VulkanBackend::DropMs(Target& t) {
    if (!t.ms) return;
    Settle(t);
    if (render_colour_ == &t.ms || render_ds_ == &t.ms) EndRender();
    Release(t.ms);
    t.ms_dirty = t.ms_stale = false;
}

// ---- full screen passes

VkShaderModule VulkanBackend::Module(const std::string& src, const char* entry, const char* profile, uint64_t& hash) {
    uint64_t profile_seed = Hash(profile, std::strlen(profile));
    uint64_t entry_seed = Hash(entry, std::strlen(entry), profile_seed);
    hash = Hash(src.data(), src.size(), entry_seed);
    auto it = modules_.find(hash);
    if (it != modules_.end()) return it->second;
    // the vertex inputs' locations by their register: ATTRn at location n
    std::string text = src;
    if (profile[0] == 'v' && text.find(": ATTR") != std::string::npos) {
        static const std::regex attr(R"((\w+\s+\w+\s*:\s*ATTR(\d+)\s*;))");
        text = std::regex_replace(text, attr, "[[vk::location($2)]] $1");
    }
    std::vector<uint32_t> code;
    std::string error;
    VkShaderModule m = VK_NULL_HANDLE;
    if (!HlslToSpirv(text, entry, profile, code, error)) {
        LOGE("vulkan: %s %s compile failed: %s", profile, entry, error.c_str());
        LOGE("%s", text.c_str());
    } else {
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, code.size() * 4, code.data()};
        if (vkCreateShaderModule(dev_, &ci, nullptr, &m) != VK_SUCCESS) m = VK_NULL_HANDLE;
        g_shaders_compiled++;
    }
    modules_[hash] = m;
    return m;
}


VkPipeline VulkanBackend::PassPipeline(const PassKey& k) {
    uint64_t h = Hash(&k, sizeof(k), 0x51ED);
    auto it = pipelines_.find(h);
    if (it != pipelines_.end()) return it->second;
    VkShaderModule vs = modules_[k.vs], ps = modules_[k.ps];
    VkPipeline p = VK_NULL_HANDLE;
    if (vs && ps) {
        const std::string& ve = pass_entry::names[k.vs];
        const std::string& pe = pass_entry::names[k.ps];
        VkPipelineShaderStageCreateInfo st[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, ve.c_str()},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, ps, pe.c_str()}};
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
                                                  VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1};
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VkSampleCountFlagBits(k.samples);
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        if (k.depth) {
            ds.depthTestEnable = ds.depthWriteEnable = VK_TRUE;
            ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
            if (k.depth == 2) {
                ds.stencilTestEnable = VK_TRUE;
                ds.front = ds.back = {VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                                      VK_COMPARE_OP_ALWAYS, 0xFF, 0xFF, 0};
            }
        }
        VkPipelineColorBlendAttachmentState cb{};
        cb.colorWriteMask = 0xF;
        if (k.blend == 1) {  // premultiplied colour, the target keeps its alpha
            cb.blendEnable = VK_TRUE;
            cb.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
            cb.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            cb.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            cb.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        } else if (k.blend >= 2) {
            cb.colorWriteMask = (k.blend - 2) & 0xF;
        }
        VkPipelineColorBlendStateCreateInfo bs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        bs.attachmentCount = k.colour ? 1 : 0;
        bs.pAttachments = &cb;
        VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 3, dyn};
        VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ri.colorAttachmentCount = k.colour ? 1 : 0;
        ri.pColorAttachmentFormats = &k.colour;
        ri.depthAttachmentFormat = k.ds;
        ri.stencilAttachmentFormat = k.ds;
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
        ci.stageCount = 2;
        ci.pStages = st;
        ci.pVertexInputState = &vi;
        ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vp;
        ci.pRasterizationState = &rs;
        ci.pMultisampleState = &ms;
        ci.pDepthStencilState = &ds;
        ci.pColorBlendState = &bs;
        ci.pDynamicState = &dy;
        ci.layout = layout_;
        if (vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &ci, nullptr, &p) != VK_SUCCESS) {
            LOGR("vulkan: a pass pipeline could not be made");
            p = VK_NULL_HANDLE;
        }
    }
    pipelines_[h] = p;
    return p;
}

void VulkanBackend::SetViewport(float x, float y, float w, float h) {
    // upside down, as Direct3D's: the shaders' y up becomes the target's rows down
    VkViewport vp{x, y + h, w, -h, 0, 1};
    vkCmdSetViewport(F().cmd, 0, 1, &vp);
}

void VulkanBackend::SetScissor(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    VkRect2D r{{std::max(0, x0), std::max(0, y0)}, {uint32_t(std::max(0, x1 - std::max(0, x0))), uint32_t(std::max(0, y1 - std::max(0, y0)))}};
    vkCmdSetScissor(F().cmd, 0, 1, &r);
}

// a pass's one target, the draw's bound targets forgotten
void VulkanBackend::PassTarget(Img* colour, Img* ds, uint32_t w, uint32_t h) {
    BeginRender(colour, ds, w, h);
    SetViewport(0, 0, float(w), float(h));
    SetScissor(0, 0, int32_t(w), int32_t(h));
    Unbind();
}

void VulkanBackend::PushDescriptors(VkDescriptorBufferInfo b0, VkDescriptorBufferInfo b1, const VkImageView* views,
                                    const VkSampler* samplers, const TexInfo* info) {
    VkWriteDescriptorSet w[10];
    VkDescriptorImageInfo ii[8];
    uint32_t n = 0;
    VkDescriptorBufferInfo bufs[2] = {b0, b1};
    for (uint32_t i = 0; i < 2; i++) {
        w[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[n].dstBinding = kBindB + i;
        w[n].descriptorCount = 1;
        w[n].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        w[n].pBufferInfo = &bufs[i];
        n++;
    }
    for (uint32_t i = 0; i < 4; i++) {
        VkImageView v = views ? views[i] : VK_NULL_HANDLE;
        if (!v) {
            uint8_t kind = info ? info[i].kind : kTexNone;
            v = kind == kTexCube ? dummy_cube_.view : kind == kTex3D ? dummy_3d_.view : dummy_2d_.view;
        }
        ii[i] = {VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        w[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[n].dstBinding = kBindT + i;
        w[n].descriptorCount = 1;
        w[n].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        w[n].pImageInfo = &ii[i];
        n++;
    }
    for (uint32_t i = 0; i < 4; i++) {
        ii[4 + i] = {samplers[i], VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
        w[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[n].dstBinding = kBindS + i;
        w[n].descriptorCount = 1;
        w[n].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        w[n].pImageInfo = &ii[4 + i];
        n++;
    }
    push_(F().cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, n, w);
}

// the full screen triangle with cb at b0 and b1, views from t0, the pass samplers (s0 linear, s1 point)
void VulkanBackend::FullScreen(uint64_t vs, uint64_t ps, const float* cb, uint32_t cb_floats, const VkImageView* views,
                               uint32_t n, uint32_t blend, uint32_t depth, uint32_t stencil_ref) {
    if (!rendering_) return;
    PassKey k;
    k.vs = vs;
    k.ps = ps;
    k.blend = blend;
    k.depth = depth;
    k.colour = render_colour_ ? render_colour_->fmt : VK_FORMAT_UNDEFINED;
    k.ds = render_ds_ ? render_ds_->fmt : VK_FORMAT_UNDEFINED;
    k.samples = uint32_t((render_colour_ ? render_colour_ : render_ds_)->samples);
    VkPipeline p = PassPipeline(k);
    if (!p) return;
    uint8_t* dst;
    float zero[4] = {};
    uint32_t bytes = std::max<uint32_t>(cb ? cb_floats * 4 : 16, 16);
    VkDeviceSize at = Ring(256, props_.limits.minUniformBufferOffsetAlignment, dst);
    std::memset(dst, 0, 256);
    std::memcpy(dst, cb ? cb : zero, std::min<uint32_t>(bytes, 256));
    VkImageView v[4] = {};
    for (uint32_t i = 0; i < n && i < 4; i++) v[i] = views[i];
    VkSampler s[4] = {pass_samplers_[0], pass_samplers_[1], pass_samplers_[0], pass_samplers_[1]};
    vkCmdBindPipeline(F().cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    bound_pipeline_ = p;
    PushDescriptors({F().ring, at, 256}, {F().ring, at, 256}, v, s, nullptr);
    vkCmdSetStencilReference(F().cmd, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_ref);
    vkCmdDraw(F().cmd, 3, 1, 0, 0);
}

void VulkanBackend::Blit(VkImageView src, const float uvrect[4], const BlitOptions& o) {
    uint64_t vh, ph;
    const app::Settings& st = app::Get();
    const bool final = o.final && (st.fxaa || st.sharpen || st.scale_filter || st.crt);
    VkShaderModule vs = Module(kBlitHlsl, "vs", "vs_5_0", vh);
    pass_entry::names[vh] = "vs";
    const char* entry = final ? "psfinal" : "psmain";
    VkShaderModule ps = Module(kBlitHlsl, entry, "ps_5_0", ph);
    pass_entry::names[ph] = entry;
    if (!ps && final) {
        ps = Module(kBlitHlsl, "psmain", "ps_5_0", ph);
        pass_entry::names[ph] = "psmain";
    }
    if (!vs || !ps) return;
    float c[12] = {uvrect[0], uvrect[1], uvrect[2], uvrect[3], o.gamma ? 1.0f : 0.0f, o.alpha ? 1.0f : 0.0f,
                   float(o.taps), o.mul};
    if (final) c[5] = float((st.fxaa && !st.smaa ? 1 : 0) | (st.scale_filter ? 2 : 0)), c[6] = float(std::min<uint32_t>(st.sharpen, 100)) / 100.0f,
               c[8] = float(std::min<uint32_t>(st.crt, 100)) / 100.0f, c[9] = kCrtLines;
    VkImageView v[2] = {src, lut_.view};
    FullScreen(vh, ph, c, 12, v, 2, o.over ? 1 : 0, 0);
}

bool VulkanBackend::DepthCopy(const State& s) {
    TextureDesc d;
    if (!s.rt.header || !s.textures[0] || !Describe(s.textures[0], d) || Format(d.format).depth || d.cube || d.depth != 1)
        return false;
    uint32_t gw, gh;
    SurfaceSize(s.rt, gw, gh);
    auto di = targets_.find(SizedTargetKey(mem::VirtualFromPhysical(s.rt.data), true, gw, gh));
    auto si = targets_.find(SizedTargetKey(d.data, true, d.width, d.height));
    if (di == targets_.end() || si == targets_.end() || di == si) return false;
    Target& dst = di->second;
    Target& src = si->second;
    uint64_t vh, ph;
    if (!Module(kDepthHlsl, "vs", "vs_5_0", vh) || !Module(kDepthHlsl, "psmain", "ps_5_0", ph)) return false;
    pass_entry::names[vh] = "vs";
    pass_entry::names[ph] = "psmain";
    Settle(src);
    Settle(dst);
    Wrote(dst);
    Transition(src.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    PassTarget(nullptr, &dst.img, dst.w, dst.h);
    VkImageView v = src.img.Sampled();
    FullScreen(vh, ph, nullptr, 0, &v, 1, 0, 1);
    dst.drawn = true;
    return true;
}

// ---- clears

void VulkanBackend::ClearRects(Target& t, const std::vector<VkRect2D>& rs, uint32_t flags, const float colour[4],
                               float z, uint32_t stencil) {
    PassTarget(t.depth ? nullptr : &t.img, t.depth ? &t.img : nullptr, t.w, t.h);
    const uint32_t mask = (flags >> 4) & 0xF;
    if (t.depth || mask == 0xF) {
        // the clear itself, rect by rect
        VkClearAttachment a{};
        if (t.depth) {
            a.aspectMask = ((flags & kClearZ) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | ((flags & kClearStencil) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
            a.clearValue.depthStencil = {z, stencil & 0xFF};
        } else {
            a.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            std::memcpy(a.clearValue.color.float32, colour, 16);
        }
        if (!a.aspectMask) return;
        std::vector<VkClearRect> cr;
        for (const VkRect2D& r : rs)
            if (r.extent.width && r.extent.height) cr.push_back({r, 0, 1});
        if (!cr.empty()) vkCmdClearAttachments(F().cmd, 1, &a, uint32_t(cr.size()), cr.data());
        return;
    }
    // some channels: drawn, as a clear writes them all (True Crime clears alpha after its world)
    uint64_t vh, ph;
    if (!Module(kClearHlsl, "vs", "vs_5_0", vh) || !Module(kClearHlsl, "pscolour", "ps_5_0", ph)) return;
    pass_entry::names[vh] = "vs";
    pass_entry::names[ph] = "pscolour";
    float cb[8] = {colour[0], colour[1], colour[2], colour[3], z, 0, 0, 0};
    for (const VkRect2D& r : rs) {
        if (!r.extent.width || !r.extent.height) continue;
        vkCmdSetScissor(F().cmd, 0, 1, &r);
        FullScreen(vh, ph, cb, 8, nullptr, 0, 2 + mask, 0);
    }
}

void VulkanBackend::FollowShape(const State& s) {
    if (s.frame_aspect <= 0) return;
    shape_by_draws_ = true;
    if (std::fabs(s.frame_aspect - aspect_) <= 1e-4f) return;
    aspect_ = s.frame_aspect;
    RescaleTargets();
}

void VulkanBackend::Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
                          uint32_t stencil) {
    FollowShape(s);
    Target* rt = (flags & kClearTarget) ? EnsureTarget(s.rt, false) : nullptr;
    Target* ds = (flags & (kClearZ | kClearStencil)) ? DepthTarget(s) : nullptr;
    std::vector<VkRect2D> rs;
    float col[4];
    Color(color, col);
    auto rect = [](const RECT& r) {
        return VkRect2D{{int32_t(r.left), int32_t(r.top)},
                        {uint32_t(std::max<long>(0, r.right - r.left)), uint32_t(std::max<long>(0, r.bottom - r.top))}};
    };
    for (Target* t : {rt, ds}) {
        if (!t) continue;
        rs.clear();
        if (count && rects) {
            for (uint32_t i = 0; i < count; i++) {
                int32_t r[4];
                std::memcpy(r, rects + size_t(i) * sizeof(r), sizeof(r));
                rs.push_back(rect(ScaledRect(*t, r[0], r[1], r[2], r[3])));
            }
        } else {
            const auto& v = s.viewport;
            rs.push_back(rect(ScaledRect(*t, int(v.x), int(v.y), int(v.x + v.w), int(v.y + v.h))));
        }
        if (!t->depth && LatchCpuWrite(*t)) UploadTarget(*t, s.rt);
        // a whole clear goes to the twin too and leaves both alike; part of one goes to img, the twin refreshed later
        bool whole = (t->depth || (flags & kClearTarget) == kClearTarget) && rs.size() == 1 && rs[0].offset.x == 0 &&
                     rs[0].offset.y == 0 && rs[0].extent.width == t->w && rs[0].extent.height == t->h;
        if (!whole) Settle(*t);
        ClearRects(*t, rs, flags, col, std::clamp(z, 0.0f, 1.0f), stencil);
        if (whole && t->ms) {
            // the twin cleared the same way, through ClearRects on it: the rendering on img ends first, or BeginRender
            // would take the same member for the same rendering and the clear would go to img again
            EndRender();
            Img keep = t->img;
            t->img = t->ms;
            ClearRects(*t, rs, flags, col, std::clamp(z, 0.0f, 1.0f), stencil);
            t->ms = t->img;
            t->img = keep;
            EndRender();
            t->ms_dirty = t->ms_stale = false;
        } else {
            Wrote(*t);
        }
        t->drawn = true;
    }
}

// ---- copies

void VulkanBackend::CopyByDraw(Target& src_t, Target& dst_t, uint32_t count, uint32_t src_rects, uint32_t dst_points) {
    Settle(dst_t);
    Wrote(dst_t);
    Transition(src_t.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    PassTarget(&dst_t.img, nullptr, dst_t.w, dst_t.h);
    float src_scale = float(src_t.w) / src_t.gw;
    float dst_scale = float(dst_t.w) / dst_t.gw;
    float dst_scale_y = float(dst_t.h) / dst_t.gh;
    bool listed = count && src_rects;
    uint32_t n = listed ? count : 1;
    for (uint32_t i = 0; i < n; i++) {
        float whole_w = float(std::min(src_t.gw, dst_t.gw));
        float whole_h = float(std::min(src_t.gh, dst_t.gh));
        DrawnRect r{.x0 = 0, .y0 = 0, .x1 = whole_w, .y1 = whole_h};
        if (listed) r = ReadDrawnRect(src_rects, dst_points, i);
        if (r.x1 <= r.x0 || r.y1 <= r.y0) continue;
        float x = r.dx * dst_scale, y = r.dy * dst_scale_y, w = (r.x1 - r.x0) * dst_scale, h = (r.y1 - r.y0) * dst_scale_y;
        int32_t right = std::min(int32_t(x + w), int32_t(dst_t.w));
        int32_t bottom = std::min(int32_t(y + h), int32_t(dst_t.h));
        if (right <= int32_t(x) || bottom <= int32_t(y)) continue;
        SetViewport(x, y, w, h);
        SetScissor(int32_t(x), int32_t(y), right, bottom);
        float uv[4] = {r.x0 / src_t.gw, r.y0 / src_t.gh, (r.x1 - r.x0) / src_t.gw, (r.y1 - r.y0) / src_t.gh};
        uint32_t taps = uint32_t(std::ceil(std::max(src_scale / dst_scale, 1.0f) - kTapsSlack));
        Blit(src_t.img.view, uv, {.alpha = true, .taps = taps});
    }
    dst_t.drawn = true;
}

void VulkanBackend::CopyByRegion(Target& src_t, Target& dst_t, uint32_t count, uint32_t src_rects, uint32_t dst_points) {
    Settle(dst_t);
    Wrote(dst_t);
    float dst_scale = float(dst_t.w) / dst_t.gw;
    float dst_scale_y = float(dst_t.h) / dst_t.gh;
    bool listed = count && src_rects;
    uint32_t n = listed ? count : 1;
    std::vector<VkImageCopy> copies;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t left = 0, top = 0, right = std::min(src_t.w, dst_t.w), bottom = std::min(src_t.h, dst_t.h);
        uint32_t dx = 0, dy = 0;
        if (listed) {
            GuestRect r = ReadGuestRect(src_rects, i);
            left = ScaleUnsigned(r.left, dst_scale);
            top = ScaleUnsigned(r.top, dst_scale_y);
            right = std::min(ScaleUnsigned(r.right, dst_scale), src_t.w);
            bottom = std::min(ScaleUnsigned(r.bottom, dst_scale_y), src_t.h);
            dx = left;
            dy = top;
            if (dst_points) {
                GuestPoint p = ReadGuestPoint(dst_points, i);
                dx = ScaleUnsigned(p.x, dst_scale);
                dy = ScaleUnsigned(p.y, dst_scale_y);
            }
        }
        if (right <= left || bottom <= top || dx >= dst_t.w || dy >= dst_t.h) continue;
        right = std::min(right, left + dst_t.w - dx);
        bottom = std::min(bottom, top + dst_t.h - dy);
        VkImageCopy c{};
        c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.srcOffset = {int32_t(left), int32_t(top), 0};
        c.dstOffset = {int32_t(dx), int32_t(dy), 0};
        c.extent = {right - left, bottom - top, 1};
        copies.push_back(c);
    }
    if (!copies.empty()) {
        Transition(src_t.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        Transition(dst_t.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyImage(F().cmd, src_t.img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_t.img.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(copies.size()), copies.data());
    }
    dst_t.drawn = true;
}

void VulkanBackend::Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects, uint32_t dst_points) {
    Target* src_t = FindTarget(src, false);
    if (!src_t || !src_t->drawn) {
        if (!CopySurfaceMemory(src, dst, count, src_rects, dst_points)) {
            LOG_FIRST(8, "vulkan: CopyRects %08X to %08X skipped", src.data, dst.data);
        } else if (Target* dst_t = FindTarget(dst, false)) {
            UploadTarget(*dst_t, dst);
        }
        return;
    }
    Settle(*src_t);
    Target* dst_t = EnsureTarget(dst, false);
    if (!dst_t || src_t == dst_t) return;
    bool same_scale = src_t->w * dst_t->gw == dst_t->w * src_t->gw && src_t->h * dst_t->gh == dst_t->h * src_t->gh;
    if (!same_scale) CopyByDraw(*src_t, *dst_t, count, src_rects, dst_points);
    else CopyByRegion(*src_t, *dst_t, count, src_rects, dst_points);
}

// ---- textures

VkImageView VulkanBackend::BindTargetTexture(const State& s, int stage, const TextureDesc& d, Target& t,
                                             DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    if (&t == draw_ds_) return VK_NULL_HANDLE;
    Settle(t);
    stages.reads.rt[stage] = true;
    if (!t.depth && LatchCpuWrite(t)) {
        if (++reloads_[t.data] <= 3)
            LOGR("vulkan: sampled target %08X %ux%u reloaded from guest memory (frame %llu)", t.data, t.gw, t.gh,
                 (unsigned long long)presents_);
        Surface su;
        su.header = s.textures[size_t(stage)];
        UploadTarget(t, su);
    }
    info.kind = kTex2D;
    Target* rt = FindTarget(s.rt, false);
    float k = float(t.w) / t.gw;
    if (!t.depth && k > kUpscaledMin && rt && rt != &t && (t.gw > rt->gw || t.gh > rt->gh)) {
        stages.reads.wide[stage] = k;
        info.flags |= kTexWide;
    }
    if (NoAlphaFormat(d.format)) info.flags |= kTexOpaque;
    // the console reads the pixels it is about to overwrite: the draw gets a copy
    if (&t == draw_rt_) {
        if (!t.fb && !CreateImage(t.fb, kBgra, t.w, t.h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
            return VK_NULL_HANDLE;
        Transition(t.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        Transition(t.fb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy c{};
        c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.extent = {t.w, t.h, 1};
        vkCmdCopyImage(F().cmd, t.img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.fb.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        Transition(t.fb, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return t.fb.view;
    }
    if (t.depth) DepthRead(d.format, info);
    Transition(t.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return t.img.Sampled();
}

bool VulkanBackend::CreateTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi) {
    Release(tx.img);
    tx = Tex{};
    tx.d = d;
    VkFormat fmt = VkFormatOf(HostFormat(fi.host));
    if (fmt == VK_FORMAT_UNDEFINED) fmt = kBgra;
    uint32_t w = d.width, h = d.height;
    tx.levels = d.levels;
    if (fi.compressed && ((w & 3) || (h & 3))) {
        w = (w + 3) & ~3u;
        h = (h + 3) & ~3u;
        tx.levels = 1;
    }
    return CreateImage(tx.img, fmt, w, h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, tx.levels,
                       d.cube ? 6 : 1, d.depth, d.cube);
}

void VulkanBackend::UploadTexture(Tex& tx, const TextureDesc& d, const uint8_t* p, const uint32_t* colours) {
    uint32_t faces = d.cube ? 6 : 1;
    uint32_t block = BlockBytes(tx.img.fmt);
    bool volume = d.depth > 1;
    uint32_t w0 = d.width, h0 = d.height;
    if (block && tx.levels == 1) w0 = (w0 + 3) & ~3u, h0 = (h0 + 3) & ~3u;
    std::vector<uint8_t> px, rows;
    for (uint32_t f = 0; f < faces; f++) {
        for (uint32_t l = 0; l < tx.levels; l++) {
            uint32_t pitch = 0;
            DecodeLevel(d, l, f, p, colours, px, pitch);
            uint32_t lw = std::max(1u, w0 >> l), lh = std::max(1u, h0 >> l);
            uint32_t slices = volume ? std::max(1u, d.depth >> l) : 1;
            uint32_t row_bytes = block ? std::max(1u, (lw + 3) / 4) * block : lw * 4;
            uint32_t n_rows = block ? std::max(1u, (lh + 3) / 4) : lh;
            size_t src_rows = pitch ? px.size() / pitch / slices : 0;
            rows.assign(size_t(row_bytes) * n_rows * slices, 0);
            for (uint32_t z = 0; z < slices; z++) {
                for (uint32_t y = 0; y < n_rows && y < src_rows; y++)
                    std::memcpy(&rows[(size_t(z) * n_rows + y) * row_bytes], &px[(size_t(z) * src_rows + y) * pitch],
                                std::min(pitch, row_bytes));
            }
            // a compressed level smaller than a block still copies a whole block's texels
            uint32_t cw = block ? std::max(lw, 4u) : lw, ch = block ? std::max(lh, 4u) : lh;
            if (block) cw = std::min(cw, std::max(1u, tx.img.w >> l)), ch = std::min(ch, std::max(1u, tx.img.h >> l));
            UploadImage(tx.img, l, f, rows.data(), row_bytes, n_rows * slices, cw, ch, slices);
        }
    }
    Transition(tx.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

VkImageView VulkanBackend::BindGuestTexture(const State& s, int stage, const TextureDesc& d, const FormatInfo& fi,
                                            DrawTextures& stages) {
    // a title's picture in its place (modern buttons, sharp text and HUD, enhanced textures), as d3d11.cpp does
    if (!d.cube && d.depth == 1 && !fi.depth) {
        auto r = FindReplacement(d.data);
        if (r && ((r->sharpened && !(r->world ? app::Get().world_textures : app::Get().sharp_2d)) || !ReplacementFits(*r, d))) r = nullptr;
        if (VkImageView v = r ? BindReplacement(*r, d, stages.levels[stage]) : VK_NULL_HANDLE) {
            stages.replaced[stage] = true;
            return v;
        }
    }
    if (draw_2d_) Sharpen2D(d);
    else SharpenWorld(d, s.tss[size_t(stage)][kTssAddressU] == 1, s.tss[size_t(stage)][kTssAddressV] == 1);
    StagePalette palette;
    ReadStagePalette(s, stage, d, palette);
    const uint64_t key = uint64_t(palette.va) << 32 | d.data;
    Tex& tx = textures_[key];
    bool same = SameTexture(tx, d);
    if (!same && !CreateTexture(tx, d, fi)) {
        textures_.erase(key);
        return VK_NULL_HANDLE;
    }
    if (tx.frame != presents_ + 1 || !same || tx.palette != palette.hash) {
        tx.frame = presents_ + 1;
        tx.palette = palette.hash;
        uint64_t sig = SurfaceSig(d.data, TotalSize(d)) ^ DirtyEpoch(d.data) ^ palette.hash;
        if (sig != tx.sig || !same) {
            tx.sig = sig;
            UploadTexture(tx, d, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), palette.va ? palette.colours : nullptr);
        }
    }
    stages.levels[stage] = tx.levels;
    if (d.cube && !fi.depth) {  // a cube whose faces the GPU draws: not copied in yet (d3d11.cpp CopyCubeTargets)
        static bool told = false;
        for (uint32_t f = 0; f < 6 && !told; f++)
            if (targets_.count(TargetMapKey(d.data + f * FaceSize(d), false)))
                told = true, LOGR("vulkan: cube %08X has faces drawn on the GPU, not copied in yet", d.data);
    }
    if (fi.depth) stages.info[stage].shadow = ShadowDepthKind(d.format);
    Transition(tx.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return tx.img.view;
}

// d3d11.cpp's BindReplacement: made again when its size changed, uploaded again (with its levels) for each version
VkImageView VulkanBackend::BindReplacement(const Replacement& r, const TextureDesc& d, uint32_t& levels) {
    constexpr uint32_t kFmtA8R8G8B8 = 0x06;
    const uint64_t key = uint64_t(0xFFFFFFFFu) << 32 | d.data;
    if (auto had = textures_.find(key); r.sharpened && (had == textures_.end() || !had->second.img || had->second.sig != r.version) &&
                                        !TakePictureBudget(presents_, r))
        return VK_NULL_HANDLE;
    Tex& tx = textures_[key];
    if (tx.frame != presents_ + 1 && !ReplacementHolds(r)) {
        Release(tx.img);
        textures_.erase(key);
        return VK_NULL_HANDLE;
    }
    tx.frame = presents_ + 1;
    if (!tx.img || tx.sig != r.version) {
        std::vector<std::vector<uint32_t>> pictures = ReplacementLevels(r);
        if (!tx.img || tx.d.width != r.width || tx.d.height != r.height || tx.levels != pictures.size()) {
            TextureDesc rd;
            rd.data = d.data;
            rd.format = kFmtA8R8G8B8;
            rd.width = r.width;
            rd.height = r.height;
            rd.levels = uint32_t(pictures.size());
            if (!CreateTexture(tx, rd, Format(kFmtA8R8G8B8))) {
                textures_.erase(key);
                return VK_NULL_HANDLE;
            }
            tx.frame = presents_ + 1;
        }
        uint32_t w = r.width, h = r.height;
        for (uint32_t l = 0; l < pictures.size(); l++) {
            UploadImage(tx.img, l, 0, pictures[l].data(), w * 4, h, w, h);
            w = std::max(w / 2, 1u);
            h = std::max(h / 2, 1u);
        }
        tx.sig = r.version;
        static uint32_t loaded = 0;
        if (++loaded == 1 || loaded % 500 == 0)
            LOGR("vulkan: %u replacement pictures loaded (the last %08X, %ux%u)", loaded, d.data, r.width, r.height);
    }
    Transition(tx.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    levels = tx.levels;
    return tx.img.view;
}

VkImageView VulkanBackend::BindTexture(const State& s, int stage, DrawTextures& stages) {
    stages.info[stage] = {};
    stages.reads.rt[stage] = false;
    stages.reads.k[stage] = 1;
    stages.reads.wide[stage] = 0;
    stages.levels[stage] = 1;
    stages.replaced[stage] = false;
    uint32_t header = s.textures[size_t(stage)];
    TextureDesc d;
    if (!header || !Describe(header, d)) return VK_NULL_HANDLE;
    const FormatInfo& fi = Format(d.format);
    stages.info[stage].kind = TextureKind(d);
    stages.info[stage].rect = d.linear;
    auto tit = targets_.find(SizedTargetKey(d.data, fi.depth, d.width, d.height));
    if (tit == targets_.end() && !fi.depth && DepthBytesOrder(d.format))
        tit = targets_.find(SizedTargetKey(d.data, true, d.width, d.height));
    if (tit == targets_.end() && fi.depth && d.linear) {
        auto big = targets_.find(TargetMapKey(d.data, true));
        if (big != targets_.end() && big->second.gw >= d.width && big->second.gh >= d.height) {
            tit = big;
            stages.reads.size[stage][0] = big->second.gw;
            stages.reads.size[stage][1] = big->second.gh;
        }
    }
    if (tit != targets_.end() && !fi.depth && !tit->second.depth && d.linear &&
        (tit->second.gw > d.width || tit->second.gh > d.height) && tit->second.gw >= d.width &&
        tit->second.gh >= d.height) {
        stages.reads.size[stage][0] = tit->second.gw;
        stages.reads.size[stage][1] = tit->second.gh;
    }
    if (tit != targets_.end() && !d.cube && d.depth == 1 && !fi.compressed)
        return BindTargetTexture(s, stage, d, tit->second, stages);
    return BindGuestTexture(s, stage, d, fi, stages);
}

// ---- the draw

void VulkanBackend::EnsureVertexShader(const State& s, const Assembled& a, DrawShaders& sh) {
    auto vit = shader_src_.find(sh.vkey);
    if (vit != shader_src_.end()) {
        sh.vh = vit->second;
        return;
    }
    std::string src = VertexHlsl(s, a, sh);
    Module(sh.quad ? QuadHlsl(std::move(src)) : src, "main", "vs_5_0", sh.vh);
    shader_src_[sh.vkey] = sh.vh;
}

void VulkanBackend::EnsurePixelShader(const PixelKey& pk, DrawShaders& sh) {
    auto pit = shader_src_.find(sh.pkey ^ kPixelKeySalt);
    if (pit != shader_src_.end()) {
        sh.ph = pit->second;
        return;
    }
    Module(PixelHlsl(pk), "main", "ps_5_0", sh.ph);
    shader_src_[sh.pkey ^ kPixelKeySalt] = sh.ph;
}

VkPipeline VulkanBackend::DrawPipeline(const DrawPipelineKey& key, uint64_t vh, uint64_t ph) {
    uint64_t h = Hash(&key, sizeof(key), 0xD4A3);
    auto it = pipelines_.find(h);
    if (it != pipelines_.end()) return it->second;
    const PsoKey& k = key.k;
    VkShaderModule vs = modules_[vh], ps = modules_[ph];
    VkPipeline p = VK_NULL_HANDLE;
    if (vs && ps) {
        VkPipelineShaderStageCreateInfo st[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main"},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, ps, "main"}};
        VkVertexInputAttributeDescription attrs[16];
        VkVertexInputBindingDescription binds[16];
        uint32_t na = 0, nb = 0;
        for (uint32_t r = 0; r < 16; r++) {
            if (!((k.regs >> r) & 1)) continue;
            uint32_t e = k.elements[r];
            attrs[na++] = {r, (e >> 8) & 0xFF, VkFormatOf(DXGI_FORMAT(e & 0xFF)), e >> 16};
        }
        for (uint32_t b = 0; b < 16; b++)
            if ((key.bindings >> b) & 1) binds[nb++] = {b, 4, VK_VERTEX_INPUT_RATE_VERTEX};  // strides set per draw
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, nb,
                                                binds, na, attrs};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
                                                  VkPrimitiveTopology(key.topology)};
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1};
        bool points = k.topo == uint32_t(Topology::Points);
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = k.fill == kFillWireframe && !points && wire_ok_ ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
        rs.cullMode = k.cull && !points ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
        rs.frontFace = k.ccw && !points ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
        rs.depthBiasEnable = k.zbias || k.zslope;
        // the console's units are a 24 bit buffer's; a float depth buffer's unit depends on the depth there: near a
        // depth of 0.5, about 2^-24, as many units
        rs.depthBiasConstantFactor = float(k.zbias);
        rs.depthBiasSlopeFactor = k.zslope;
        rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VkSampleCountFlagBits(std::max<uint32_t>(k.samples, 1));
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        ds.depthTestEnable = k.zen;
        ds.depthWriteEnable = k.zwrite;
        ds.depthCompareOp = VkCmp(Cmp(k.zfunc));
        ds.stencilTestEnable = k.sten;
        VkStencilOpState so{VkStencil(StencilOp(k.sfail)), VkStencil(StencilOp(k.spass)), VkStencil(StencilOp(k.szfail)),
                            VkCmp(Cmp(k.sfunc)), k.smask & 0xFF, k.swmask & 0xFF, 0};
        ds.front = ds.back = so;
        VkPipelineColorBlendAttachmentState cb{};
        cb.blendEnable = k.blend;
        cb.srcColorBlendFactor = VkBlend(Blend(k.src, false));
        cb.dstColorBlendFactor = VkBlend(Blend(k.dst, false));
        cb.colorBlendOp = VkBlendOpOf(BlendOp(k.op));
        cb.srcAlphaBlendFactor = VkBlend(Blend(k.src, true));
        cb.dstAlphaBlendFactor = VkBlend(Blend(k.dst, true));
        cb.alphaBlendOp = cb.colorBlendOp;
        cb.colorWriteMask = k.wmask & 0xF;
        VkPipelineColorBlendStateCreateInfo bs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        bs.attachmentCount = key.colour ? 1 : 0;
        bs.pAttachments = &cb;
        VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                                VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE};
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0,
                                            nb ? 5u : 4u, dyn};
        VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ri.colorAttachmentCount = key.colour ? 1 : 0;
        ri.pColorAttachmentFormats = &key.colour;
        ri.depthAttachmentFormat = key.ds;
        ri.stencilAttachmentFormat = key.ds;
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
        ci.stageCount = 2;
        ci.pStages = st;
        ci.pVertexInputState = &vi;
        ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vp;
        ci.pRasterizationState = &rs;
        ci.pMultisampleState = &ms;
        ci.pDepthStencilState = &ds;
        ci.pColorBlendState = &bs;
        ci.pDynamicState = &dy;
        ci.layout = layout_;
        if (vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &ci, nullptr, &p) != VK_SUCCESS) {
            LOGR("vulkan: a draw pipeline could not be made");
            p = VK_NULL_HANDLE;
        }
    }
    pipelines_[h] = p;
    return p;
}

VkSampler VulkanBackend::Sampler(const D3D12_SAMPLER_DESC& sd) {
    uint64_t h = Hash(&sd, sizeof(sd));
    auto it = samplers_.find(h);
    if (it != samplers_.end()) return it->second;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    int f = int(sd.Filter);
    bool aniso = (f & 0x55) == 0x55 && (f & 0x40);
    si.minFilter = ((f >> 4) & 1) || aniso ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.magFilter = ((f >> 2) & 1) || aniso ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = (f & 1) || aniso ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    auto address = [&](D3D12_TEXTURE_ADDRESS_MODE m) {
        VkSamplerAddressMode a = VkAddress(m);
        return a == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE && !mirror_once_ ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT : a;
    };
    si.addressModeU = address(sd.AddressU);
    si.addressModeV = address(sd.AddressV);
    si.addressModeW = address(sd.AddressW);
    si.mipLodBias = std::clamp(sd.MipLODBias, -props_.limits.maxSamplerLodBias, props_.limits.maxSamplerLodBias);
    si.anisotropyEnable = aniso && aniso_ok_ && sd.MaxAnisotropy > 1;
    si.maxAnisotropy = std::min(float(std::max(1u, sd.MaxAnisotropy)), props_.limits.maxSamplerAnisotropy);
    si.compareEnable = (f & 0x80) != 0;
    si.compareOp = si.compareEnable ? VkCmp(sd.ComparisonFunc) : VK_COMPARE_OP_NEVER;
    si.minLod = sd.MinLOD;
    si.maxLod = sd.MaxLOD >= 1e30f ? VK_LOD_CLAMP_NONE : sd.MaxLOD;
    // Vulkan's borders are black or white: the nearest of those
    float lum = sd.BorderColor[0] + sd.BorderColor[1] + sd.BorderColor[2];
    si.borderColor = sd.BorderColor[3] < 0.5f ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
                     : lum > 1.5f             ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                                              : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    VkSampler s = VK_NULL_HANDLE;
    vkCreateSampler(dev_, &si, nullptr, &s);
    samplers_[h] = s;
    return s;
}

void VulkanBackend::SetViewportScissor(const State& s, uint32_t gw, const DrawConstants& dc) {
    const Target* b = bound_rt_ ? bound_rt_ : bound_ds_;
    float W = float(b->w), H = float(b->h);
    SetViewport(0, 0, W, H);
    float sx = W / gw, sy = b->gh ? H * s.aa_y / b->gh : sx;
    int32_t x0 = int32_t(SqueezedX(dc.hud, s.viewport.x) * sx);
    int32_t y0 = int32_t(s.viewport.y * sy);
    int32_t x1 = int32_t(SqueezedX(dc.hud, s.viewport.x + s.viewport.w) * sx);
    int32_t y1 = int32_t((s.viewport.y + s.viewport.h) * sy);
    if (s.scissor_count) {
        x0 = int32_t(SqueezedX(dc.hud, float(s.scissors[0])) * sx);
        y0 = int32_t(s.scissors[1] * sy);
        x1 = int32_t(SqueezedX(dc.hud, float(s.scissors[2])) * sx);
        y1 = int32_t(s.scissors[3] * sy);
    }
    if (s.squeeze_margin) {
        const int32_t edge = int32_t(SqueezedX(dc.hud, s.squeeze_margin < 0 ? 0.0f : dc.hud[1] * 2) * sx);
        x0 = s.squeeze_margin < 0 ? 0 : edge;
        x1 = s.squeeze_margin < 0 ? edge : int32_t(W);
    }
    SetScissor(std::clamp<int32_t>(x0, 0, int32_t(W)), std::clamp<int32_t>(y0, 0, int32_t(H)),
               std::clamp<int32_t>(x1, 0, int32_t(W)), std::clamp<int32_t>(y1, 0, int32_t(H)));
}

void VulkanBackend::DrawGeometry(const Assembled& a) {
    VkCommandBuffer cmd = F().cmd;
    VkBuffer bufs[16];
    VkDeviceSize offsets[16], strides[16];
    for (uint32_t i = 0; i < a.buffer_count; i++) {
        const VertexBuffer& b = a.buffers[i];
        uint8_t* dst;
        offsets[i] = Ring(std::max(b.bytes, 4u), 16, dst);
        std::memcpy(dst, b.src, b.bytes);
        bufs[i] = F().ring;
        strides[i] = b.stride;
    }
    if (a.buffer_count) vkCmdBindVertexBuffers2(cmd, 0, a.buffer_count, bufs, offsets, nullptr, strides);
    if (a.index_count) {
        uint32_t ibytes = a.index_count * (a.index16 ? 2 : 4);
        uint8_t* dst;
        VkDeviceSize at = Ring(ibytes, 16, dst);
        std::memcpy(dst, a.index_src, ibytes);
        vkCmdBindIndexBuffer(cmd, F().ring, at, a.index16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cmd, a.index_count, 1, 0, a.base_vertex, 0);
    } else {
        vkCmdDraw(cmd, a.draw_count, 1, 0, 0);
    }
}

void VulkanBackend::Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) {
    FollowShape(s);
    if (const State* sprites = PointSpriteStages(s, prim)) return Draw(*sprites, prim, start, count, indices);
    if (s.blank_format && s.textures[0] && (::kernel::R32(s.textures[0] + 12) >> 8 & 0xFF) == s.blank_format) {
        Clear(s, 0, nullptr, kClearTarget, 0xFF000000u, 0, 0);
        return;
    }
    if (DepthCopy(s)) return;
    if (diag::SkippedDraw(s.vs_handle)) return;
    DrawAdjust adjust;
    if (g_draw_filter) g_draw_filter(s, adjust);
    if (adjust.skip) return;
    Assembled& a = asm_;
    if (!Assemble(s, prim, start, count, indices, a)) return;
    // points need a size written by the vertex shader here, which the generated ones do not yet: left out
    if (a.topology == Topology::Points) {
        // none in Fight Night Round 2 (menus and a fight): said once, for a title that has them
        static bool told = false;
        if (!told) told = true, LOGR("vulkan: point draws are not drawn yet (%u vertices, vs %08X)", a.draw_count, s.vs_handle);
        return;
    }
    if (!BindTargets(s)) return;

    DrawShaders sh = ClassifyShaders(s, a, count);
    if (sh.prog) EnsureProgramHash(s);
    sh.vkey = VertexKey(s, a, sh);
    EnsureVertexShader(s, a, sh);
    // stage textures (uploads and copies end the rendering), then the targets again
    DrawTextures stages;
    draw_rt_ = bound_rt_;
    draw_ds_ = bound_ds_;
    draw_2d_ = a.pretransformed || ScreenDraw(s);
    for (int i = 0; i < 4; i++) stages.view[i] = BindTexture(s, i, stages);
    if (!BindTargets(s)) return;
    PixelKey pk = MakePixelKey(s, stages.info);
    pk.quad = sh.quad;
    static const bool wbuffer = [] {
        const char* e = std::getenv("XBE_WBUFFER");
        return !(e && *e == '0');
    }();
    pk.wbuf = wbuffer && s.rs[kRsZEnable] == 2 && bound_ds_ ? 1 : 0;
    sh.pkey = Hash(&pk, sizeof(pk));
    EnsurePixelShader(pk, sh);
    if (!modules_[sh.vh] || !modules_[sh.ph]) return;

    PsoKey k;
    PipelineTargets pt{.rt = bound_rt_ != nullptr, .rtfmt = bound_rt_ ? uint32_t(DXGI_FORMAT_B8G8R8A8_UNORM) : 0u,
                       .ds = bound_ds_ != nullptr, .ds_scale = bound_ds_ ? float(bound_ds_->h) / bound_ds_->gh : 1.0f,
                       .samples = bound_ms_ ? msaa_ : 1};
    BuildPipelineKey(s, a, sh.vh, sh.ph, pt, k);
    if (!adjust.depth_test) k.zen = k.zwrite = 0;
    k.zbias += adjust.depth_bias;
    float wdepth[4] = {float(k.zbias) * s.zscale / kDepth24Max, k.zslope, 1.0f / (s.zscale + 1.0f),
                       sh.prog ? 1.0f : s.zscale * s.inv_wfar};
    if (pk.wbuf) k.zbias = 0, k.zslope = 0;
    DrawPipelineKey key{};
    key.k = k;
    switch (PrimitiveTopology(a)) {
        case D3D_PRIMITIVE_TOPOLOGY_LINELIST: key.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
        case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP: key.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP: key.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
        default: key.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
    }
    for (uint32_t i = 0; i < a.buffer_count; i++) key.bindings |= 1u << i;
    key.colour = bound_rt_ ? kBgra : VK_FORMAT_UNDEFINED;
    key.ds = bound_ds_ ? ds_fmt_ : VK_FORMAT_UNDEFINED;
    VkPipeline p = DrawPipeline(key, sh.vh, sh.ph);
    if (!p) return;

    GuestExtent size;
    SurfaceSize(bound_rt_ ? s.rt : s.zs, size.w, size.h);
    size = DrawnExtent(s, size);
    DrawConstants c{};
    std::memcpy(c.wdepth, wdepth, sizeof(wdepth));
    float stretch = bound_rt_ ? XStretch(aspect_, guest_h_, bound_rt_->gw, bound_rt_->gh) : 0;
    c.hud[0] = HudSqueeze(s, a, aspect_, stretch);
    c.hud[2] = DepthTested(s) ? 1.0f : 0.0f;
    c.hud[3] = pk.wbuf ? 1.0f : 0.0f;
    if (bound_rt_)
        NoteSqueeze(s, a, bound_rt_->data, bound_rt_->gw, bound_rt_->gh, bound_rt_->w, aspect_, stretch, c.hud[0]);
    c.hud[1] = (bound_rt_ ? bound_rt_->gw : guest_w_) * 0.5f / s.aa_x;
    if (c.hud[0] != 1 && !s.squeeze_beyond) {
        Span span = DrawSpan(s, a, c.hud[1] * 2);
        if (span == kSpanNone) c.hud[0] = -c.hud[0];
        if (span == kSpanViewport) c.hud[0] = 1;
    }
    if (HudPiece(s)) {
        float lo, hi;
        if (ProgramExtent(s, a, lo, hi)) c.hud_move[0] = HudMove(s, aspect_, c.hud[1], lo, hi);
    }
    SqueezeBeyond(s, c.hud);
    Pillarbox(s, a, aspect_, stretch, c.hud, c.zclip + 2, float(bound_rt_ ? bound_rt_->gh : guest_h_) / s.aa_y);
    FillSurfaceConstants(s, size, c);
    if (k.topo == uint32_t(Topology::Lines)) {
        const Target* t = bound_rt_ ? bound_rt_ : bound_ds_;
        c.surf[3] = t && t->gh ? float(t->h) * s.aa_y / float(t->gh) : 1.0f;
    }
    FillFogConstants(s, sh.prog, c);
    FillCombinerConstants(s, c);
    FillTextureConstants(s, stages.reads, c);
    if (sh.fixed_transform) {
        FillTransformConstants(s, size, c);
        FillLightConstants(s, sh.fk, c);
    }
    // the constants and samplers, then the rendering (their uploads come first), then the draw
    const VkDeviceSize align = props_.limits.minUniformBufferOffsetAlignment;
    uint8_t* dst;
    VkDeviceSize vsc_at = Ring(sizeof(s.vsc), align, dst);
    std::memcpy(dst, s.vsc.data(), sizeof(s.vsc));
    VkDeviceSize dc_at = Ring(sizeof(c), align, dst);
    std::memcpy(dst, &c, sizeof(c));
    VkSampler smp[4];
    bool clamp = UnitTexcoords(a);
    uint32_t aniso = app::Get().aniso;
    for (int i = 0; i < 4; i++)
        smp[i] = Sampler(StageSampler(s, i, stages.levels[i], stages.info[i].shadow, clamp, aniso, stages.replaced[i]));
    Target* rt = bound_rt_;
    Target* ds = bound_ds_;
    const bool ms = bound_ms_;
    BeginRender(rt ? (ms ? &rt->ms : &rt->img) : nullptr, ds ? (ms ? &ds->ms : &ds->img) : nullptr, (rt ? rt : ds)->w,
                (rt ? rt : ds)->h);
    VkCommandBuffer cmd = F().cmd;
    if (bound_pipeline_ != p) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bound_pipeline_ = p);
    PushDescriptors({F().ring, vsc_at, sizeof(s.vsc)}, {F().ring, dc_at, sizeof(c)}, stages.view, smp, stages.info);
    float bf[4];
    BlendFactor(s, bf);
    vkCmdSetBlendConstants(cmd, bf);
    vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, SimpleState(s, kMStencilRef) & 0xFF);
    SetViewportScissor(s, size.w, c);
    DrawGeometry(a);
}

// ---- present

void VulkanBackend::UploadGammaRamp() {
    constexpr int kRed = 0, kGreen = 256, kBlue = 512;
    ramp_dirty_ = false;
    uint8_t px[256 * 4];
    bool identity = true;
    for (int i = 0; i < 256; i++) {
        px[i * 4] = ramp_[kBlue + i];
        px[i * 4 + 1] = ramp_[kGreen + i];
        px[i * 4 + 2] = ramp_[kRed + i];
        px[i * 4 + 3] = 255;
        identity &= ramp_[kRed + i] == i && ramp_[kGreen + i] == i && ramp_[kBlue + i] == i;
    }
    UploadImage(lut_, 0, 0, px, sizeof(px), 1, 256, 1);
    Transition(lut_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    gamma_ = !identity;
}

void VulkanBackend::ResizeSwap() {
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(static_cast<SDL_Window*>(app::Window()), &pw, &ph);
    if (!swap_stale_ && uint32_t(pw) == bb_w_ && uint32_t(ph) == bb_h_) return;
    if (pw <= 0 || ph <= 0) return;
    SubmitAndWait();
    CreateSwapchain();
}

// d3d11.cpp's SmaaFrame: edges, weights, then the blend, each a full screen pass into an image of the target's size
VkImageView VulkanBackend::SmaaFrame(Target& t) {
    if (smaa_failed_) return VK_NULL_HANDLE;
    const VkImageUsageFlags lookup = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!smaa_area_) {
        if (!CreateImage(smaa_area_, VK_FORMAT_R8G8_UNORM, kSmaaAreaWidth, kSmaaAreaHeight, lookup) ||
            !CreateImage(smaa_search_, VK_FORMAT_R8_UNORM, kSmaaSearchWidth, kSmaaSearchHeight, lookup)) {
            smaa_failed_ = true;
            return VK_NULL_HANDLE;
        }
        // UploadImage counts rows in 4 byte texels: these lookups go up a row at a time
        for (uint32_t y = 0; y < kSmaaAreaHeight; y++) {
            uint8_t* dst;
            VkDeviceSize at = Ring(kSmaaAreaWidth * 2, 16, dst);
            std::memcpy(dst, kSmaaArea + size_t(y) * kSmaaAreaWidth * 2, kSmaaAreaWidth * 2);
            Transition(smaa_area_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy c{at, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, int32_t(y), 0}, {kSmaaAreaWidth, 1, 1}};
            vkCmdCopyBufferToImage(F().cmd, F().ring, smaa_area_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        }
        {
            uint8_t* dst;
            VkDeviceSize at = Ring(kSmaaSearchWidth * kSmaaSearchHeight, 16, dst);
            std::memcpy(dst, kSmaaSearch, kSmaaSearchWidth * kSmaaSearchHeight);
            Transition(smaa_search_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy c{at, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kSmaaSearchWidth, kSmaaSearchHeight, 1}};
            vkCmdCopyBufferToImage(F().cmd, F().ring, smaa_search_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        }
        Transition(smaa_area_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        Transition(smaa_search_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    if (smaa_[0].w != t.w || smaa_[0].h != t.h) {
        for (Img& p : smaa_) {
            Release(p);
            if (!CreateImage(p, kBgra, t.w, t.h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)) {
                smaa_failed_ = true;
                return VK_NULL_HANDLE;
            }
        }
    }
    const float c[8] = {0, 0, 1, 1, 1.0f / t.w, 1.0f / t.h, float(t.w), float(t.h)};
    auto pass = [&](const char* vse, const char* pse, Img& dst, std::initializer_list<VkImageView> views) {
        uint64_t vh, ph;
        if (!Module(kSmaaHlsl, vse, "vs_5_0", vh) || !Module(kSmaaHlsl, pse, "ps_5_0", ph)) return false;
        pass_entry::names[vh] = vse;
        pass_entry::names[ph] = pse;
        PassTarget(&dst, nullptr, t.w, t.h);
        FullScreen(vh, ph, c, 8, views.begin(), uint32_t(views.size()), 0, 0);
        EndRender();
        Transition(dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return true;
    };
    Transition(t.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!pass("vsedge", "psedge", smaa_[0], {t.img.view}) ||
        !pass("vsweight", "psweight", smaa_[1], {smaa_[0].view, smaa_area_.view, smaa_search_.view}) ||
        !pass("vsblend", "psblend", smaa_[2], {t.img.view, smaa_[1].view})) {
        smaa_failed_ = true;
        LOGE("vulkan: SMAA could not be made, the frame goes without it");
        return VK_NULL_HANDLE;
    }
    return smaa_[2].view;
}

void VulkanBackend::BlitFrame(VkImageView frame) {
    float aspect = DrawnAspect(), shown = std::min(app::ShownAspect(), aspect);
    float w = float(bb_w_), h = float(bb_h_);
    float vw = std::min(w, h * shown);
    float vh = vw / shown;
    SetViewport((w - vw) / 2, (h - vh) / 2, vw, vh);
    SetScissor(0, 0, int32_t(bb_w_), int32_t(bb_h_));
    float part = std::min(1.0f, shown / aspect);
    float uv[4] = {(1 - part) / 2, 0, part, 1};
    Blit(frame, uv, {.gamma = gamma_, .final = true});
}

void VulkanBackend::Present(const Surface& front) {
    ResizeSwap();
    Target* t = EnsureTarget(front, false);
    if (t && LatchCpuWrite(*t)) UploadTarget(*t, front);
    if (t) Settle(*t);
    if (ramp_dirty_) UploadGammaRamp();
    // F12 (and XBE_VK_SNAP=N: the Nth frame, for tests): the frame as the title drew it, at render scale
    static const std::vector<uint64_t> snaps = [] {
        std::vector<uint64_t> v;
        if (const char* e = std::getenv("XBE_VK_SNAP"))
            for (const char* p = e; *p;) {
                v.push_back(std::strtoull(p, const_cast<char**>(&p), 10));
                while (*p == ',' || *p == ' ') p++;
            }
        return v;
    }();
    bool snap = std::find(snaps.begin(), snaps.end(), presents_ + 1) != snaps.end();
    // XBE_VK_SNAP_GAME=1: the title's frame alone, at render scale; else the window as shown, the settings window too
    static const bool game_only = [] {
        const char* e = std::getenv("XBE_VK_SNAP_GAME");
        return e && *e == '1';
    }();
    bool shot = app::TakeScreenshotRequest() || snap;
    if (t && shot && game_only) {
        std::vector<uint8_t> px;
        if (ReadBack(t->img, t->w, t->h, px)) app::SaveScreenshot(std::move(px), t->w, t->h);
        shot = false;
    }
    if (t) Transition(t->img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VkImageView frame = t ? t->img.view : VK_NULL_HANDLE;
    if (t && app::Get().smaa)
        if (VkImageView smoothed = SmaaFrame(*t)) frame = smoothed;
    Frame& f = F();
    uint32_t index = 0;
    VkResult acq = vkAcquireNextImageKHR(dev_, swap_, UINT64_MAX, f.acquired, VK_NULL_HANDLE, &index);
    if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
        swap_stale_ = true;
        SubmitAndWait();
        presents_++;
        return;
    }
    Img& bb = swap_imgs_[index];
    bb.layout = VK_IMAGE_LAYOUT_UNDEFINED;  // its old picture is not kept
    Transition(bb, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    EndRender();
    {
        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = bb.view;
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color = {{0, 0, 0, 1}};
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {bb_w_, bb_h_}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        vkCmdBeginRendering(f.cmd, &ri);
        rendering_ = true;
        render_colour_ = &bb;
        render_ds_ = nullptr;
    }
    if (frame) BlitFrame(frame);
    RenderUi();
    EndRender();
    // a screenshot of the window: the back buffer copied out with the frame, read once the frame is done
    VkBuffer shot_buf = VK_NULL_HANDLE;
    VmaAllocation shot_alloc = nullptr;
    VmaAllocationInfo shot_info{};
    if (shot) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = VkDeviceSize(bb_w_) * bb_h_ * 4;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo aci{};
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        if (vmaCreateBuffer(vma_, &bi, &aci, &shot_buf, &shot_alloc, &shot_info) == VK_SUCCESS) {
            Transition(bb, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy c{};
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {bb_w_, bb_h_, 1};
            vkCmdCopyImageToBuffer(f.cmd, bb.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shot_buf, 1, &c);
        } else {
            shot_buf = VK_NULL_HANDLE;
        }
    }
    Transition(bb, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    vkEndCommandBuffer(f.cmd);
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &f.acquired;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &f.cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &presented_[index];
    vkQueueSubmit(queue_, 1, &si, f.fence);
    f.submitted = true;
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &presented_[index];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swap_;
    pi.pImageIndices = &index;
    VkResult pr = vkQueuePresentKHR(queue_, &pi);
    if (shot_buf) {
        vkWaitForFences(dev_, 1, &f.fence, VK_TRUE, UINT64_MAX);
        vmaInvalidateAllocation(vma_, shot_alloc, 0, VK_WHOLE_SIZE);
        const uint8_t* p = static_cast<const uint8_t*>(shot_info.pMappedData);
        app::SaveScreenshot(std::vector<uint8_t>(p, p + size_t(bb_w_) * bb_h_ * 4), bb_w_, bb_h_);
        vmaDestroyBuffer(vma_, shot_buf, shot_alloc);
    }
    // suboptimal alone (a Mac reports it while the window is on a scaled display) keeps the chain: ResizeSwap remakes it
    // when the window's size changes
    if (pr == VK_ERROR_OUT_OF_DATE_KHR) swap_stale_ = true;
    // the next frame's slot: its last use done, its ring and garbage free
    frame_ = (frame_ + 1) % kFrames;
    Frame& n = F();
    if (n.submitted) {
        vkWaitForFences(dev_, 1, &n.fence, VK_TRUE, UINT64_MAX);
        vkResetFences(dev_, 1, &n.fence);
        n.submitted = false;
    }
    n.used = 0;
    for (Img& i : n.garbage) Free(i);
    n.garbage.clear();
    for (auto& [b, a] : n.buffers) vmaDestroyBuffer(vma_, b, a);
    n.buffers.clear();
    BeginCommands();
    Unbind();
    presents_++;
    // textures unused for ten seconds go
    if (presents_ % 60 == 0 && textures_.size() > 2048) {
        for (auto it = textures_.begin(); it != textures_.end();) {
            if (it->second.frame + 600 < presents_) {
                Release(it->second.img);
                it = textures_.erase(it);
            } else {
                ++it;
            }
        }
    }
    ApplySettings();
}

// the settings window, the frame counter and a title's own ImGui (GameInfo::ui), drawn over the frame shown
void VulkanBackend::InitUi() {
    if (!ImGui::GetCurrentContext()) return;  // a host without the settings window
    VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr,
                                  VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, 16, 1, &size};
    if (vkCreateDescriptorPool(dev_, &pi, nullptr, &ui_pool_) != VK_SUCCESS) return;
    ImGui_ImplVulkan_InitInfo ii{};
    ii.Instance = instance_;
    ii.PhysicalDevice = gpu_;
    ii.Device = dev_;
    ii.QueueFamily = family_;
    ii.Queue = queue_;
    ii.DescriptorPool = ui_pool_;
    ii.MinImageCount = 2;
    ii.ImageCount = uint32_t(std::max<size_t>(swap_images_.size(), 2));
    ii.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    ii.UseDynamicRendering = true;
    static const VkFormat colour = kBgra;
    ii.PipelineRenderingCreateInfo = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ii.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    ii.PipelineRenderingCreateInfo.pColorAttachmentFormats = &colour;
    std::lock_guard lock(app::UiLock());
    ui_ = ImGui_ImplVulkan_Init(&ii);
    if (!ui_) LOGE("vulkan: the settings window could not start");
}

void VulkanBackend::RenderUi() {
    // frames a second for the counter (Settings::show_fps)
    fps_n_++;
    auto now = std::chrono::steady_clock::now();
    if (double el = std::chrono::duration<double>(now - fps_t_).count(); el >= 0.5) {
        fps_ = fps_n_ / el;
        fps_n_ = 0;
        fps_t_ = now;
    }
    if (!ui_ || !rendering_) return;
    std::lock_guard lock(app::UiLock());
    // the SDL backend's NewFrame asks AppKit for the mouse, which macOS allows on the window thread only: the size
    // and time are set here, the events come from the host's loop (ImGui_ImplSDL3_ProcessEvent)
    ImGuiIO& io = ImGui::GetIO();
    auto* win = static_cast<SDL_Window*>(app::Window());
    int w = 0, h = 0;
    SDL_GetWindowSize(win, &w, &h);
    io.DisplaySize = ImVec2(float(std::max(w, 1)), float(std::max(h, 1)));
    io.DisplayFramebufferScale = ImVec2(w ? float(bb_w_) / float(w) : 1.0f, h ? float(bb_h_) / float(h) : 1.0f);
    io.DeltaTime = std::max(1e-4f, std::chrono::duration<float>(now - ui_t_).count());
    ui_t_ = now;
    app::FeedPad();
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    app::DrawHud(fps_);
    app::DrawOverlay();
    if (app::kGame.ui) app::kGame.ui(fps_);
    ImGui::Render();
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), F().cmd);
    bound_pipeline_ = VK_NULL_HANDLE;
}

void VulkanBackend::ApplySettings() {
    // the msaa setting 1, 2, 3: MSAA 2x, 4x, 8x; a change settles and drops every twin, the next draws make new ones
    static const uint32_t kSamples[] = {1, 2, 4, 8};
    uint32_t want_ms = kSamples[std::min<uint32_t>(app::Get().msaa, 3)];
    while (want_ms > 1 && !(props_.limits.framebufferColorSampleCounts & props_.limits.framebufferDepthSampleCounts & want_ms))
        want_ms /= 2;  // the most the GPU has
    if (want_ms != msaa_) {
        for (auto& [key, t] : targets_) DropMs(t);
        msaa_ = want_ms;
        Unbind();
        LOGR("vulkan: MSAA %ux", msaa_);
    }
    float aspect = app::FrameAspect();
    if (!shape_by_draws_ && std::fabs(aspect - aspect_) > 1e-4f) {
        aspect_ = aspect;
        RescaleTargets();
    }
    float want = app::RenderScale(guest_h_);
    static float pending = 0;
    static std::chrono::steady_clock::time_point since;
    auto now = std::chrono::steady_clock::now();
    if (std::fabs(want - scale_) <= 1e-4f) return;
    if (std::fabs(want - pending) > 1e-4f) {
        pending = want;
        since = now;
        return;
    }
    if (now - since < std::chrono::milliseconds(500)) return;
    scale_ = want;
    RescaleTargets();
}

void VulkanBackend::RescaleTargets() {
    for (auto& [key, t] : targets_) DropMs(t);
    Unbind();
    EndRender();
    for (auto it = targets_.begin(); it != targets_.end();) {
        Target& old = it->second;
        if (old.depth) {
            Release(old.img);
            Release(old.fb);
            it = targets_.erase(it);
            continue;
        }
        Target t;
        t.gw = old.gw;
        t.gh = old.gh;
        if (!CreateTarget(t)) {
            Release(old.img);
            Release(old.fb);
            it = targets_.erase(it);
            continue;
        }
        Transition(old.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        PassTarget(&t.img, nullptr, t.w, t.h);
        float uv[4] = {0, 0, 1, 1};
        Blit(old.img.view, uv, {.alpha = true});
        EndRender();
        t.data = old.data;
        t.bytes = old.bytes;
        t.epoch = old.epoch;
        t.sig = old.sig;
        t.drawn = old.drawn;
        t.linear32 = old.linear32;
        t.swizzled32 = old.swizzled32;
        t.read = std::move(old.read);
        Release(old.img);
        Release(old.fb);
        old = std::move(t);
        ++it;
    }
    LOGR("vulkan: render scale %.2f, %zu targets kept", scale_, targets_.size());
}

// when the Vulkan renderer cannot start: frames are taken and dropped, the title runs on
class BlankBackend final : public Backend {
public:
    bool Init(uint32_t, uint32_t) override { return true; }
    void Clear(const State&, uint32_t, const uint8_t*, uint32_t, uint32_t, float, uint32_t) override {}
    void Draw(const State&, uint32_t, uint32_t, uint32_t, const uint8_t*) override {}
    void Copy(const Surface&, const Surface&, uint32_t, uint32_t, uint32_t) override {}
    void Present(const Surface&) override {}
    void Sync(uint32_t, uint32_t) override {}
    void SyncLate(uint32_t) override {}
    void Flush() override {}
    void SetGamma(const uint8_t*) override {}
    void GetReport(uint32_t report) override {
        kernel::W32(report + 8, 100000);
        kernel::W32(report + 12, 0);
    }
};

// a shader blob as d3d_common's shader cache keeps them (unused by this renderer, which keeps SPIR-V modules)
struct Blob final : ID3DBlob {
    std::vector<uint8_t> bytes;
    unsigned long refs = 1;
    void* GetBufferPointer() override { return bytes.data(); }
    size_t GetBufferSize() override { return bytes.size(); }
    unsigned long AddRef() override { return ++refs; }
    unsigned long Release() override {
        unsigned long r = --refs;
        if (!r) delete this;
        return r;
    }
};

}  // namespace

std::unique_ptr<Backend> CreateBackend() { return std::make_unique<VulkanBackend>(); }
std::unique_ptr<Backend> CreateFallbackBackend() { return std::make_unique<BlankBackend>(); }

}  // namespace gpu

HRESULT D3DCreateBlob(size_t size, ID3DBlob** out) {
    auto* b = new gpu::Blob;
    b->bytes.resize(size);
    *out = b;
    return S_OK;
}
