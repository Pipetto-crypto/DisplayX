#pragma once

#include "vulkan/vk_layer.h"
#include "logger.hpp"
#include "id.hpp"

#include <vulkan/vulkan.h>
#include <unistd.h>
#include <unordered_map>
#include <mutex>
#include <X11/Xlib-xcb.h>
#include <X11/Xlib.h>
#include <xcb/xcb.h>
#include <sys/epoll.h>
#include <vulkan/vulkan_xcb.h>
#include <vulkan/vulkan_xlib.h>
#include <vector>
#include <thread>
#include <sys/socket.h>
#include <sys/eventfd.h>
#include <sys/un.h>
#include <memory>
#include <cstring>

#include <android/hardware_buffer.h>
#include <libsync.h>

#undef VK_LAYER_EXPORT
#if defined(WIN32)
#define VK_LAYER_EXPORT extern "C" __declspec(dllexport)
#else
#define VK_LAYER_EXPORT extern "C"
#endif

#define AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM 5

template <typename T>
void* GetKey(T item) {
    return *(void**) item;
}

#define VK_WRAP_NON_DISPATCHABLE_HANDLE(type, obj) ((type)(uintptr_t)(obj))
#define VK_UNWRAP_NON_DISPATCHABLE_HANDLE(handle, type, variable) \
	type *variable = (type *)(uintptr_t)handle;

std::unordered_map<void *, VkLayerInstanceDispatchTable> instanceDispatch;
std::unordered_map<void *, VkInstance> instanceMap;
std::unordered_map<void *, std::shared_ptr<struct device>> deviceDispatch;                             
std::unordered_map<uint8_t, struct fake_swapchain *> swapchains;
std::unordered_map<VkQueue, std::shared_ptr<struct queue>> queues;
std::unordered_map<VkSemaphore, std::shared_ptr<struct semaphore>> semaphores;

ID id;
std::mutex global_lock;

std::thread networkListeningThread;
int displayx_server_fd;
int epoll_fd;
int stop_fd;

typedef std::lock_guard<std::mutex> scoped_lock;
typedef std::unique_lock<std::mutex> unique_lock;

#define GETPROCADDR(func) \
if (!strcmp(pName, "vk" #func)) \
    return (PFN_vkVoidFunction)&DisplayX_##func;

struct semaphore {
	VkSemaphore handle;
};

struct queue {
	std::shared_ptr<struct device> device;
	VkQueue handle;
};

struct device {
	VkPhysicalDevice physical;
	VkDevice handle;
	VkLayerDispatchTable table;
	std::shared_ptr<struct queue> queue;
	std::vector<std::shared_ptr<struct queue>> queueList;
};

struct fake_surface {
	VkInstance instance;
	xcb_connection_t *conn;
	xcb_window_t window;
	std::vector<VkSurfaceFormatKHR> formats;
	VkPresentModeKHR presentMode;
	uint32_t minImageCount;
};

struct fake_swapchain_image {
	AHardwareBuffer *ahb;
	VkDeviceMemory memory;
	uint32_t width;
	uint32_t height;
	VkImage handle;
	bool available;
};

struct fake_swapchain {
	struct fake_surface *surface;
	std::shared_ptr<struct device> device;
	uint32_t imageCount;
	uint32_t width;
	uint32_t height;
	uint32_t presentMode;
	uint32_t format;
	uint32_t colorSpace;
	std::vector<std::shared_ptr<struct fake_swapchain_image>> images;
	uint32_t currentImage;
	uint8_t id;
	uint64_t presentId;

	std::mutex acquireMtx;
	std::condition_variable acquireCv;

	std::mutex presentMtx;
	std::condition_variable presentCv;
};

namespace DisplayXCodes {
	static constexpr int CREATE_SWAPCHAIN = 1;
	static constexpr int DESTROY_SWAPCHAIN = 2;
	static constexpr int PRESENT = 3;
	static constexpr int PRESENT_COMPLETE = 4;
}
