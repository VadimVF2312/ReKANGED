// The Switch vk::Context: NVK (mesa-switch, linked loaderless) on the default nwindow through VK_NN_vi_surface.
//
// The Android context is built around SDL's window, an ImGui pass and a multi-slot mailbox composited by the main
// thread. The Switch front end has none of those: the game's render thread publishes a finished guest frame into a
// mailbox image (vk_backend.cpp) and then calls EndPublishSlot on the same thread, which blits the image over the
// swapchain image and presents without waiting for the GPU. No ImGui, no upscaler shaders; the blit already scales the
// guest frame to the panel.
#include "vk_context.h"

#include <switch.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_vi.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

#include "android_app.h"
#include "core/log.h"
#include "switch_platform.h"

namespace vk {

namespace {
Context* g_active = nullptr;

constexpr VkFormat kMailboxFormat = VK_FORMAT_R8G8B8A8_UNORM;

VkImageMemoryBarrier ColorBarrier(VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access,
                                  VkAccessFlags dst_access) {
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return b;
}

void DestroyMailboxImage(VkDevice device, MailboxFrame& m) {
    if (m.view) vkDestroyImageView(device, m.view, nullptr);
    if (m.image) vkDestroyImage(device, m.image, nullptr);
    if (m.mem) vkFreeMemory(device, m.mem, nullptr);
    m = MailboxFrame{};
}
}  // namespace

Context* ActiveContext() { return g_active; }

bool Context::Init(SDL_Window*, const std::filesystem::path& cache_dir) {
    cache_dir_ = cache_dir;
    g_active = this;
    std::error_code ec;
    std::filesystem::create_directories(cache_dir_, ec);

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "rekanged";
    app.applicationVersion = 1;
    app.pEngineName = "littlerecomp";
    app.apiVersion = VK_API_VERSION_1_1;

    const char* instance_exts[] = {"VK_KHR_surface", "VK_NN_vi_surface"};
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = instance_exts;
    VkResult rc = vkCreateInstance(&ici, nullptr, &instance_);
    if (rc != VK_SUCCESS) {
        LOGE("vk: vkCreateInstance failed: %d (is NVK in this NRO?)", int(rc));
        return false;
    }
    port::Breadcrumb("vk instance");

    VkViSurfaceCreateInfoNN sci{};
    sci.sType = VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN;
    sci.window = nwindowGetDefault();
    rc = vkCreateViSurfaceNN(instance_, &sci, nullptr, &surface_);
    if (rc != VK_SUCCESS) {
        LOGE("vk: vkCreateViSurfaceNN failed: %d", int(rc));
        return false;
    }

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance_, &count, nullptr);
    if (count == 0) {
        LOGE("vk: NVK exposed no physical device");
        return false;
    }
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(instance_, &count, devices.data());
    physical_ = devices[0];

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(physical_, &props);
    gpu_name_ = props.deviceName;
    vk_version_ = std::to_string(VK_API_VERSION_MAJOR(props.apiVersion)) + "." +
                  std::to_string(VK_API_VERSION_MINOR(props.apiVersion)) + "." +
                  std::to_string(VK_API_VERSION_PATCH(props.apiVersion));
    point_size_max_ = props.limits.pointSizeRange[1];
    min_ubo_align_ = props.limits.minUniformBufferOffsetAlignment;
    vkGetPhysicalDeviceMemoryProperties(physical_, &mem_props_);
    port::Breadcrumb("vk physical device");

    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(physical_, &features);
    has_bc_ = features.textureCompressionBC;
    has_aniso_ = features.samplerAnisotropy;
    max_aniso_ = props.limits.maxSamplerAnisotropy;
    has_wireframe_ = features.fillModeNonSolid;
    has_precise_occlusion_ = features.occlusionQueryPrecise;
    has_lazy_memory_ = false;
    has_timeline_sem_ = false;

    uint32_t family_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical_, &family_count, nullptr);
    std::vector<VkQueueFamilyProperties> families(family_count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical_, &family_count, families.data());
    queue_family_ = ~0u;
    for (uint32_t i = 0; i < family_count; i++) {
        if (!(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(physical_, i, surface_, &present);
        if (present) {
            queue_family_ = i;
            break;
        }
        if (queue_family_ == ~0u) queue_family_ = i;
    }
    if (queue_family_ == ~0u) {
        LOGE("vk: no graphics queue family");
        return false;
    }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = queue_family_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;

    VkPhysicalDeviceFeatures want{};
    want.samplerAnisotropy = has_aniso_ ? VK_TRUE : VK_FALSE;
    want.fillModeNonSolid = has_wireframe_ ? VK_TRUE : VK_FALSE;
    want.textureCompressionBC = has_bc_ ? VK_TRUE : VK_FALSE;
    // The shared D3D8 backend assumes these whenever the device offers them (the Android context enables the same
    // set): depth bias clamping, per-render-target blending and precise occlusion queries.
    want.depthBiasClamp = features.depthBiasClamp;
    want.independentBlend = features.independentBlend;
    want.occlusionQueryPrecise = features.occlusionQueryPrecise;

    const char* device_exts[] = {"VK_KHR_swapchain"};
    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = device_exts;
    dci.pEnabledFeatures = &want;
    rc = vkCreateDevice(physical_, &dci, nullptr, &device_);
    if (rc != VK_SUCCESS) {
        LOGE("vk: vkCreateDevice failed: %d", int(rc));
        return false;
    }
    vkGetDeviceQueue(device_, queue_family_, 0, &queue_);
    port::Breadcrumb("vk device");

    if (!CreateSwapchain()) return false;
    port::Breadcrumb("vk swapchain");
    if (!CreateFrameSync()) return false;
    port::Breadcrumb("vk sync");

    LoadPipelineCache();
    if (!shader_cache_.Init(device_, cache_dir_ / "shaders.cache")) {
        LOGW("vk: shader cache could not be opened; compiling every shader each run");
    }
    LOGI("vk: %s, Vulkan %s, swapchain %ux%u format %d, mailbox format %d", gpu_name_.c_str(), vk_version_.c_str(),
         extent_.width, extent_.height, int(swap_format_), int(kMailboxFormat));
    return true;
}

void Context::Shutdown() {
    StopCacheWriter();
    if (device_ != VK_NULL_HANDLE) vkDeviceWaitIdle(device_);
    SaveCaches();
    shader_cache_.Shutdown();
    DestroyMailbox();
    DestroyFrameSync();
    DestroySwapchain();
    if (pipeline_cache_) vkDestroyPipelineCache(device_, pipeline_cache_, nullptr);
    pipeline_cache_ = VK_NULL_HANDLE;
    if (device_) vkDestroyDevice(device_, nullptr);
    device_ = VK_NULL_HANDLE;
    if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);
    surface_ = VK_NULL_HANDLE;
    if (instance_) vkDestroyInstance(instance_, nullptr);
    instance_ = VK_NULL_HANDLE;
    g_active = nullptr;
}

bool Context::Suspend() {
    suspended_ = true;
    return true;
}

bool Context::Resume(SDL_Window*) {
    suspended_ = false;
    resume_pending_ = false;
    return true;
}

void Context::NotifyResized() { needs_recreate_ = true; }

bool Context::RenderFrame(const std::function<void()>&, bool) { return !suspended_; }

void Context::WaitIdle() {
    if (device_ != VK_NULL_HANDLE) vkDeviceWaitIdle(device_);
}

int Context::BeginPublishSlot(uint32_t width, uint32_t height, MailboxFrame*& out_slot) {
    out_slot = nullptr;
    if (device_ == VK_NULL_HANDLE || !width || !height) return -1;
    std::lock_guard<std::mutex> lock(mailbox_mutex_);

    // in turn, so an image is written again only after the presents of the frames between
    const int chosen = (latest_slot_ + 1) % kMailboxSlots;
    if (int p = mailbox_present_[chosen]; p >= 0) {
        WaitPresent(presents_[p]);
        mailbox_present_[chosen] = -1;
    }

    MailboxFrame& m = mailbox_[size_t(chosen)];
    if (m.image == VK_NULL_HANDLE || m.width != width || m.height != height) {
        if (m.image != VK_NULL_HANDLE) {
            std::lock_guard<std::mutex> queue_lock(queue_mutex_);
            vkDeviceWaitIdle(device_);
        }
        DestroyMailboxImage(device_, m);
        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = kMailboxFormat;
        ici.extent = {width, height, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(device_, &ici, nullptr, &m.image) != VK_SUCCESS) {
            LOGE("vk: mailbox image %ux%u failed", width, height);
            m = MailboxFrame{};
            return -1;
        }
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(device_, m.image, &req);
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (vkAllocateMemory(device_, &mai, nullptr, &m.mem) != VK_SUCCESS ||
            vkBindImageMemory(device_, m.image, m.mem, 0) != VK_SUCCESS) {
            LOGE("vk: mailbox memory %ux%u failed", width, height);
            DestroyMailboxImage(device_, m);
            return -1;
        }
        VkImageViewCreateInfo vci{};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.image = m.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = kMailboxFormat;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(device_, &vci, nullptr, &m.view) != VK_SUCCESS) {
            DestroyMailboxImage(device_, m);
            return -1;
        }
        m.width = width;
        m.height = height;
    }
    m.generation = latest_gen_;
    writing_slot_ = chosen;
    out_slot = &m;
    return chosen;
}

void Context::WaitPresent(PresentSlot& p) {
    if (!p.submitted) return;
    const auto t0 = std::chrono::steady_clock::now();
    vkWaitForFences(device_, 1, &p.fence, VK_TRUE, UINT64_MAX);
    p.submitted = false;
    present_wait_ns_ += uint64_t(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
}

void Context::EndPublishSlot(int slot, bool, uint64_t generation) {
    if (slot < 0 || slot >= kMailboxSlots || device_ == VK_NULL_HANDLE || queue_ == VK_NULL_HANDLE) return;
    MailboxFrame* mb = nullptr;
    {
        std::lock_guard<std::mutex> lock(mailbox_mutex_);
        latest_slot_ = slot;
        latest_gen_ = generation;
        writing_slot_ = -1;
        mb = &mailbox_[size_t(slot)];
    }
    if (!mb->image || !swapchain_) return;

    std::lock_guard<std::mutex> queue_lock(queue_mutex_);
    if (app::AndroidSettings().gpu_sync) vkDeviceWaitIdle(device_);
    PresentSlot& ps = presents_[next_present_];
    WaitPresent(ps);  // its commands and its semaphore are free again
    if (needs_recreate_ && !RecreateSwapchain()) return;

    uint32_t image_index = 0;
    const auto acquire_t0 = std::chrono::steady_clock::now();
    VkResult rc = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX, ps.image_available, VK_NULL_HANDLE, &image_index);
    if (rc == VK_ERROR_OUT_OF_DATE_KHR) {
        if (!RecreateSwapchain()) return;
        rc = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX, ps.image_available, VK_NULL_HANDLE, &image_index);
    }
    present_wait_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now() - acquire_t0).count());
    // SUBOPTIMAL still hands over a usable image (and, unlike OUT_OF_DATE, has already signalled
    // image_available), so the frame is shown and the swapchain is rebuilt after the present.
    if (rc == VK_SUBOPTIMAL_KHR) needs_recreate_ = true;
    if (rc != VK_SUCCESS && rc != VK_SUBOPTIMAL_KHR) {
        LOG_FIRST(4, "vk: vkAcquireNextImageKHR failed: %d", int(rc));
        return;
    }

    VkCommandBuffer cmd = ps.cmd;
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);

    // The backend submitted the copy into the mailbox image just before this call and left it in
    // SHADER_READ_ONLY_OPTIMAL: the blit waits for it here, on the GPU.
    VkImageMemoryBarrier to_src =
        ColorBarrier(mb->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &to_src);

    VkImageMemoryBarrier to_dst =
        ColorBarrier(images_[image_index], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                     VK_ACCESS_TRANSFER_WRITE_BIT);
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &to_dst);

    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {int32_t(mb->width), int32_t(mb->height), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[1] = {int32_t(extent_.width), int32_t(extent_.height), 1};
    vkCmdBlitImage(cmd, mb->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, images_[image_index],
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);

    VkImageMemoryBarrier to_present =
        ColorBarrier(images_[image_index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                     VK_ACCESS_TRANSFER_WRITE_BIT, 0);
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &to_present);
    vkEndCommandBuffer(cmd);

    VkSemaphore render_done = render_done_[image_index % kMaxSwapImages];
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    // The acquire fence of the image just dequeued from NWindow gates the blit; the compositor is told the frame is
    // ready through render_done. ALL_COMMANDS also covers the layout barrier that starts from TOP_OF_PIPE, so the
    // swapchain image is not transitioned before the compositor has released it.
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &ps.image_available;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &render_done;
    vkResetFences(device_, 1, &ps.fence);
    if (vkQueueSubmit(queue_, 1, &si, ps.fence) != VK_SUCCESS) {
        LOGE("vk: present submit failed");
        return;
    }
    ps.submitted = true;
    mailbox_present_[slot] = next_present_;
    next_present_ = (next_present_ + 1) % kPresents;
    VkPresentInfoKHR pi{};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &render_done;
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &image_index;
    VkResult pr = vkQueuePresentKHR(queue_, &pi);
    if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) needs_recreate_ = true;
    else if (pr != VK_SUCCESS) LOG_FIRST(4, "vk: vkQueuePresentKHR failed: %d", int(pr));
    if (generation == 1) LOGR("vk: first frame presented (%dx%d -> %dx%d)", mb->width, mb->height, extent_.width,
                              extent_.height);
    last_presented_gen_ = generation;
    // Cache persistence is scheduled by vk_backend (SaveCachesAsync) and handled by the background writer thread;
    // nothing on this per-frame path touches the SD card.
}

void Context::InvalidatePublished() {}

bool Context::CreateSwapchain() {
    VkSurfaceCapabilitiesKHR caps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_, surface_, &caps) != VK_SUCCESS) {
        LOGE("vk: no surface capabilities");
        return false;
    }
    uint32_t format_count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &format_count, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(std::max(1u, format_count));
    if (format_count) vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &format_count, formats.data());
    swap_format_ = VK_FORMAT_R8G8B8A8_UNORM;
    swap_color_space_ = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    bool found = format_count == 0;
    for (uint32_t i = 0; i < format_count; i++) {
        if (formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            swap_format_ = formats[i].format;
            swap_color_space_ = formats[i].colorSpace;
            found = true;
            break;
        }
    }
    for (uint32_t i = 0; i < format_count && !found; i++) {
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM) {
            swap_format_ = formats[i].format;
            swap_color_space_ = formats[i].colorSpace;
            found = true;
        }
    }
    if (!found && format_count) {
        swap_format_ = formats[0].format;
        swap_color_space_ = formats[0].colorSpace;
    }

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == 0xFFFFFFFFu || extent.height == 0xFFFFFFFFu) {
        extent.width = logical_w_;
        extent.height = logical_h_;
        extent.width = std::clamp(extent.width, caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp(extent.height, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    extent_ = extent;
    logical_w_ = extent.width;
    logical_h_ = extent.height;

    uint32_t image_count = std::max(caps.minImageCount, 3u);
    if (caps.maxImageCount) image_count = std::min(image_count, caps.maxImageCount);

    VkSwapchainCreateInfoKHR ci{};
    ci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    ci.surface = surface_;
    ci.minImageCount = image_count;
    ci.imageFormat = swap_format_;
    ci.imageColorSpace = swap_color_space_;
    ci.imageExtent = extent_;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    ci.clipped = VK_TRUE;
    VkResult rc = vkCreateSwapchainKHR(device_, &ci, nullptr, &swapchain_);
    if (rc != VK_SUCCESS) {
        LOGE("vk: vkCreateSwapchainKHR failed: %d (%ux%u, format %d)", int(rc), extent_.width, extent_.height,
             int(swap_format_));
        return false;
    }
    uint32_t got = 0;
    vkGetSwapchainImagesKHR(device_, swapchain_, &got, nullptr);
    images_.resize(got);
    vkGetSwapchainImagesKHR(device_, swapchain_, &got, images_.data());
    LOGI("vk: swapchain %ux%u, %u images, present FIFO", extent_.width, extent_.height, got);
    return true;
}

void Context::DestroySwapchain() {
    if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
    images_.clear();
    image_views_.clear();
    framebuffers_.clear();
}

bool Context::CreateFrameSync() {
    VkCommandPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = queue_family_;
    if (vkCreateCommandPool(device_, &pci, nullptr, &cmd_pool_) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = cmd_pool_;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkSemaphoreCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (PresentSlot& p : presents_) {
        if (vkAllocateCommandBuffers(device_, &ai, &p.cmd) != VK_SUCCESS) return false;
        if (vkCreateFence(device_, &fci, nullptr, &p.fence) != VK_SUCCESS) return false;
        if (vkCreateSemaphore(device_, &sci, nullptr, &p.image_available) != VK_SUCCESS) return false;
    }
    for (VkSemaphore& s : render_done_) {
        if (vkCreateSemaphore(device_, &sci, nullptr, &s) != VK_SUCCESS) return false;
    }
    return true;
}

void Context::DestroyFrameSync() {
    for (VkSemaphore& s : render_done_) {
        if (s) vkDestroySemaphore(device_, s, nullptr);
        s = VK_NULL_HANDLE;
    }
    for (PresentSlot& p : presents_) {
        if (p.image_available) vkDestroySemaphore(device_, p.image_available, nullptr);
        if (p.fence) vkDestroyFence(device_, p.fence, nullptr);
        p = PresentSlot{};
    }
    for (int& p : mailbox_present_) p = -1;
    if (cmd_pool_) vkDestroyCommandPool(device_, cmd_pool_, nullptr);
    cmd_pool_ = VK_NULL_HANDLE;
}

bool Context::RecreateSwapchain() {
    if (device_ == VK_NULL_HANDLE || surface_ == VK_NULL_HANDLE) return false;
    vkDeviceWaitIdle(device_);
    DestroySwapchain();
    needs_recreate_ = false;
    return CreateSwapchain();
}

void Context::DestroyMailbox() {
    for (MailboxFrame& m : mailbox_) DestroyMailboxImage(device_, m);
    latest_slot_ = -1;
}

void Context::LoadPipelineCache() {
    std::vector<uint8_t> blob;
    if (FILE* f = std::fopen((cache_dir_ / "pipeline.cache").string().c_str(), "rb")) {
        std::fseek(f, 0, SEEK_END);
        long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (size > 0) {
            blob.resize(size_t(size));
            if (std::fread(blob.data(), 1, blob.size(), f) != blob.size()) blob.clear();
        }
        std::fclose(f);
    }
    VkPipelineCacheCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    ci.initialDataSize = blob.size();
    ci.pInitialData = blob.empty() ? nullptr : blob.data();
    if (vkCreatePipelineCache(device_, &ci, nullptr, &pipeline_cache_) != VK_SUCCESS) {
        LOGW("vk: pipeline cache could not be created");
        pipeline_cache_ = VK_NULL_HANDLE;
    }
}

namespace {

uint64_t SteadyMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

}  // namespace

// Runs off the render thread at a low priority, so neither the snapshots nor the writes compete with the game's threads.
void Context::CacheWriterLoop() {
    port::BackgroundThread();
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(cache_save_mutex_);
            cache_save_cv_.wait(lk, [this] { return cache_writer_stop_ || cache_save_requested_; });
            if (cache_writer_stop_) break;
            cache_save_requested_ = false;
        }
        CacheSaveJob job;
        job.has_shader = shader_cache_.SaveSnapshot(job.shader_bytes, job.shader_version, job.shader_count);
        size_t size = 0;
        if (pipeline_cache_ != VK_NULL_HANDLE &&
            vkGetPipelineCacheData(device_, pipeline_cache_, &size, nullptr) == VK_SUCCESS && size) {
            size += 256u << 10;  // the cache may grow before the second call
            job.pipeline_bytes.resize(size);
            job.has_pipeline =
                vkGetPipelineCacheData(device_, pipeline_cache_, &size, job.pipeline_bytes.data()) == VK_SUCCESS && size;
            job.pipeline_bytes.resize(job.has_pipeline ? size : 0);
        }
        const uint64_t t0 = SteadyMs();
        if (job.has_shader) {
            const std::filesystem::path path = cache_dir_ / "shaders.cache";
            if (vk_sh::WriteFileAtomic(path, job.shader_bytes.data(), job.shader_bytes.size())) {
                shader_cache_.MarkSaved(job.shader_version);
                LOGR("vk_sh: saved %zu SPIR-V shaders to %s in background (%llu ms)", job.shader_count,
                     path.string().c_str(), (unsigned long long)(SteadyMs() - t0));
            } else {
                LOGW("vk_sh: failed to save %s in background", path.string().c_str());
            }
        }
        if (job.has_pipeline) {
            const std::filesystem::path path = cache_dir_ / "pipeline.cache";
            if (vk_sh::WriteFileAtomic(path, job.pipeline_bytes.data(), job.pipeline_bytes.size())) {
                LOGR("vk: saved pipeline.cache (%zu bytes) in background (%llu ms)", job.pipeline_bytes.size(),
                     (unsigned long long)(SteadyMs() - t0));
            } else {
                LOGW("vk: failed to save %s in background", path.string().c_str());
            }
        }
        SavePipelineList();
    }
}

void Context::StopCacheWriter() {
    {
        std::lock_guard<std::mutex> lk(cache_save_mutex_);
        cache_writer_stop_ = true;
    }
    cache_save_cv_.notify_all();
    if (save_thread_.joinable()) save_thread_.join();
    std::lock_guard<std::mutex> lk(cache_save_mutex_);
    cache_writer_stop_ = false;
    cache_save_requested_ = false;
}

void Context::SaveCaches() {
    if (device_ == VK_NULL_HANDLE) return;
    shader_cache_.FlushToDisk();
    SavePipelineList();
    if (pipeline_cache_ == VK_NULL_HANDLE || cache_dir_.empty()) return;
    size_t size = 0;
    if (vkGetPipelineCacheData(device_, pipeline_cache_, &size, nullptr) != VK_SUCCESS || !size) return;
    std::vector<uint8_t> blob(size);
    if (vkGetPipelineCacheData(device_, pipeline_cache_, &size, blob.data()) != VK_SUCCESS || !size) return;
    const std::filesystem::path path = cache_dir_ / "pipeline.cache";
    if (!vk_sh::WriteFileAtomic(path, blob.data(), size)) {
        LOGW("vk: failed to save %s", path.string().c_str());
        return;
    }
    LOGR("vk: saved pipeline.cache (%zu bytes)", size);
}

void Context::SaveCachesAsync() {
    if (device_ == VK_NULL_HANDLE || cache_dir_.empty()) return;
    {
        std::lock_guard<std::mutex> lk(cache_save_mutex_);
        cache_save_requested_ = true;
        if (!save_thread_.joinable()) {
            cache_writer_stop_ = false;
            save_thread_ = std::thread([this] { CacheWriterLoop(); });
        }
    }
    cache_save_cv_.notify_one();
}

namespace {
constexpr uint32_t kPsoListMagic = 0x4C4F5350u;  // "PSOL"
constexpr uint32_t kPsoListVersion = 1;
constexpr size_t kMaxPsoRecords = 4096;
}  // namespace

std::vector<uint8_t> Context::PipelineRecords(uint32_t record_size) {
    std::lock_guard<std::mutex> lk(pso_list_mutex_);
    pso_record_size_ = record_size;
    pso_list_.clear();
    pso_list_dirty_ = false;
    if (FILE* f = std::fopen((cache_dir_ / "pipelines.list").string().c_str(), "rb")) {
        uint32_t hdr[4] = {};
        if (std::fread(hdr, sizeof(hdr), 1, f) == 1 && hdr[0] == kPsoListMagic && hdr[1] == kPsoListVersion &&
            hdr[2] == record_size && hdr[3] <= kMaxPsoRecords) {
            pso_list_.resize(size_t(hdr[3]) * record_size);
            if (!pso_list_.empty() && std::fread(pso_list_.data(), pso_list_.size(), 1, f) != 1) pso_list_.clear();
        }
        std::fclose(f);
    }
    return pso_list_;
}

void Context::AddPipelineRecord(const void* record, uint32_t record_size) {
    std::lock_guard<std::mutex> lk(pso_list_mutex_);
    if (record_size != pso_record_size_ || pso_list_.size() >= kMaxPsoRecords * record_size) return;
    const uint8_t* p = static_cast<const uint8_t*>(record);
    pso_list_.insert(pso_list_.end(), p, p + record_size);
    pso_list_dirty_ = true;
}

bool Context::SavePipelineList() {
    std::vector<uint8_t> file;
    {
        std::lock_guard<std::mutex> lk(pso_list_mutex_);
        if (!pso_list_dirty_ || !pso_record_size_) return true;
        const uint32_t hdr[4] = {kPsoListMagic, kPsoListVersion, pso_record_size_,
                                 uint32_t(pso_list_.size() / pso_record_size_)};
        file.resize(sizeof(hdr) + pso_list_.size());
        std::memcpy(file.data(), hdr, sizeof(hdr));
        std::memcpy(file.data() + sizeof(hdr), pso_list_.data(), pso_list_.size());
        pso_list_dirty_ = false;
    }
    const std::filesystem::path path = cache_dir_ / "pipelines.list";
    if (vk_sh::WriteFileAtomic(path, file.data(), file.size())) return true;
    LOGW("vk: failed to save %s", path.string().c_str());
    std::lock_guard<std::mutex> lk(pso_list_mutex_);
    pso_list_dirty_ = true;
    return false;
}

uint32_t Context::FindMemoryType(uint32_t type_bits, VkMemoryPropertyFlags required,
                                 VkMemoryPropertyFlags preferred) const {
    auto score = [&](uint32_t i) {
        if (!(type_bits & (1u << i))) return -1;
        const auto& t = mem_props_.memoryTypes[i];
        if ((t.propertyFlags & required) != required) return -1;
        return (t.propertyFlags & preferred) == preferred ? 2 : 1;
    };
    uint32_t best = ~0u;
    int best_score = -1;
    for (uint32_t i = 0; i < mem_props_.memoryTypeCount; i++) {
        int s = score(i);
        if (s > best_score) best_score = s, best = i;
    }
    if (best == ~0u) {
        for (uint32_t i = 0; i < mem_props_.memoryTypeCount && best == ~0u; i++)
            if (type_bits & (1u << i)) best = i;
    }
    return best == ~0u ? 0u : best;
}

bool Context::GetSemaphoreCounter(VkSemaphore, uint64_t&) const { return false; }
VkResult Context::WaitTimelineSemaphore(VkSemaphore, uint64_t, uint64_t) const { return VK_TIMEOUT; }

bool Context::SupportsVertexFormat(VkFormat format) const {
    switch (format) {
        case VK_FORMAT_R32G32B32A32_SFLOAT:
        case VK_FORMAT_R32G32B32_SFLOAT:
        case VK_FORMAT_R32G32_SFLOAT:
        case VK_FORMAT_R32_SFLOAT:
        case VK_FORMAT_R16G16B16A16_SINT:
        case VK_FORMAT_R16G16B16A16_SNORM:
        case VK_FORMAT_R16G16_SINT:
        case VK_FORMAT_R16G16_SNORM:
        case VK_FORMAT_R16_SINT:
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8_UNORM:
        case VK_FORMAT_R8_UNORM:
            return true;
        default:
            return true;
    }
}

}  // namespace vk
