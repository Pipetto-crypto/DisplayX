#include "displayx_layer.hpp"

static int writeRequest(int fd, const void *data, size_t len) {
	const char *buf = (const char *)data;

	ssize_t n = send(fd, buf, len, 0);
	if (n < 0 || static_cast<size_t>(n) < len)
		return -1;

	return 0;	
}

static int writeAncillaryRequest(int fd, void *data, size_t len, int ancillaryFd) {
	char *buf = static_cast<char *>(data);
	bool sendFd = ancillaryFd > -1;
	
	std::vector<char> control_buffer(sendFd ? CMSG_SPACE(sizeof(int)) : 0);

	struct iovec iov{};
	iov.iov_base = buf;
	iov.iov_len = len;

 	struct msghdr msg{};
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;

	if (sendFd) {
		msg.msg_control = control_buffer.data();
		msg.msg_controllen = control_buffer.size();

		struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
		cmsg->cmsg_level = SOL_SOCKET;
		cmsg->cmsg_type = SCM_RIGHTS;
		cmsg->cmsg_len = CMSG_LEN(sizeof(int));
		*reinterpret_cast<int*>(CMSG_DATA(cmsg)) = ancillaryFd;
	}
	
	ssize_t n = sendmsg(fd, &msg, 0);
    if (n < 0 || static_cast<size_t>(n) < iov.iov_len) {
    	return -1;
    }

	return 0;	
}

static int64_t getCurrentTimeNanos() {                                                                              
	struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

static void networkThreadLoop() {
	static constexpr int MAX_EVENTS = 1024;
	
	std::array<struct epoll_event, MAX_EVENTS> events;

	Logger::log("info", "Spawning listening thread %d waiting for upcoming requests", gettid());

	int n;
	while (!stopped && (n = epoll_wait(epoll_fd, events.data(), events.size(), -1))) {
		if (stopped) {
			Logger::log("info", "Killing listening thread %d", gettid());
			return;
		}
		
		for (int i = 0; i < n; i++) {
    		if (events[i].events & (EPOLLERR | EPOLLHUP)) {
	    		epoll_ctl(epoll_fd, EPOLL_CTL_DEL, events[i].data.fd, nullptr);
	    		close(events[i].data.fd);
	        	continue;
	    	}
	     
	    	if (events[i].events & EPOLLIN) {
	    		uint32_t requestCode;
	    		char buf[1024];

	    		struct iovec iov{};
	    		iov.iov_base = buf;
	    		iov.iov_len = 1024;
	    		            
	    		std::vector<char> control_buf(CMSG_SPACE(sizeof(int)));
	    		                    
	    		struct msghdr msg{};
	    		msg.msg_iov = &iov;
	    		msg.msg_iovlen = 1;
	    		msg.msg_control = control_buf.data();
	    		msg.msg_controllen = control_buf.size();
	    		            
	    		ssize_t size = recvmsg(events[i].data.fd, &msg, 0);
	    		                    
	    		struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);                     

	        	if (size < 0) {
	        		if (errno == EAGAIN || errno == EINTR)
	        	    	continue;
	        	
	        	    epoll_ctl(epoll_fd, EPOLL_CTL_DEL, events[i].data.fd, nullptr);
	        	    close(events[i].data.fd);
	        	    continue;
	        	}
	        	                
	        	if (size == 0 || static_cast<size_t>(size) < 4 || (msg.msg_flags & (MSG_CTRUNC | MSG_TRUNC))) {
	        		if (cmsg != nullptr) {
	        			int fd = *reinterpret_cast<int*>(CMSG_DATA(cmsg));
	        		    close(fd);
	        		}
	        		
	        		epoll_ctl(epoll_fd, EPOLL_CTL_DEL, events[i].data.fd, nullptr);
	        		close(events[i].data.fd);
	        		continue;
	        	}

				memcpy(&requestCode, buf, 4);
				
	        	switch (requestCode) {
	        		case DisplayXCodes::PRESENT_COMPLETE:
	            	{
	            		if (static_cast<size_t>(size) < 8)
	            			continue;

	            		uint32_t swapchainCount;
	            		memcpy(&swapchainCount, buf + 4, 4);

						uint32_t start = 8;

	            		for (uint32_t i = 0; i < swapchainCount; i++) {
	            			uint8_t id;
	            			uint64_t presentId;
	            			uint32_t indexCount;
	            			
							memcpy(&id, buf + start, 1);
							start = start + 1;

							memcpy(&presentId, buf + start, 8);
							start = start + 8;
							
							memcpy(&indexCount, buf + start, 4);
							start = start + 4;
							
							std::vector<uint32_t> indexes(indexCount);
							memcpy(indexes.data(), buf + start, indexCount * sizeof(uint32_t));
							
							start = start + indexCount * sizeof(uint32_t);
							
							if (static_cast<size_t>(size) < start)
								continue;
							
							{
								scoped_lock l(global_lock);
							
								auto swapchain = getSwapchain(id);
								if (!swapchain)
									continue;

								if (presentId != UINT64_MAX) {
									unique_lock lock(swapchain->presentMtx);
									swapchain->presentId = presentId;
									swapchain->presentCv.notify_all();
								}

								unique_lock lock(swapchain->acquireMtx);
								for (auto &index : indexes)
									swapchain->images[index]->available = true;
								
								if (swapchain->presentMode == VK_PRESENT_MODE_FIFO_KHR)
									swapchain->acquireCv.notify_all();
							}
	            		}
	                	break;
	            	}
	            	case DisplayXCodes::RESET_STATE:
	            	{    
	            		if (static_cast<size_t>(size) < 5)
	            			continue;

	            		uint8_t id;

	            		memcpy(&id, buf + 4, 1);
						
						{
							scoped_lock l(global_lock);

							Logger::log("info", "Restoring swapchain state %d", id);
	            			
	            			auto swapchain = getSwapchain(id);
	            			if (!swapchain)
	            				continue;

							swapchain->valid = false;
	            			swapchain->presentCv.notify_all();
	            			swapchain->acquireCv.notify_all();
	            		}
	            	}
	            	default:
	            		break;            
	        	}
			}
		}
	}
}

__attribute__((constructor))
static void init() {                
	stop_fd = eventfd(0, EFD_NONBLOCK);
	epoll_fd = epoll_create1(0);

	struct epoll_event event{};
	event.data.fd = stop_fd;
	event.events = EPOLLIN;
	epoll_ctl(epoll_fd, EPOLL_CTL_ADD, stop_fd, &event);

	stopped = false;
	networkListeningThread = std::thread(networkThreadLoop);
}

__attribute__((destructor))
static void finish() {
	stopped = true;
	int val = 1;
	write(stop_fd, &val, 4);
	
	if (networkListeningThread.joinable()) 
		networkListeningThread.join();
		
	close(epoll_fd);
	close(stop_fd);
}

static void unlink_vk_struct(VkBaseInStructure *createInfo, const VkBaseInStructure **current, VkBaseInStructure **prev) {
   if (!*prev)
      createInfo->pNext = (*current)->pNext;
   else
      (*prev)->pNext = (*current)->pNext;

   *current = (*current)->pNext;
}

static std::vector<const VkBaseInStructure *> unlink_from_chain(VkBaseInStructure *info, std::vector<VkStructureType> types) {
	const VkBaseInStructure *current = (VkBaseInStructure *)info->pNext;
	std::vector<const VkBaseInStructure *> unlinked;
	VkBaseInStructure *prev = nullptr;

	while (current != nullptr) {
		auto it = std::find(types.begin(), types.end(), current->sType);
		if (it != types.end()) {
          	unlinked.push_back(current);
          	unlink_vk_struct(info, &current, &prev);
        	continue;
      	}
      	
      	prev = (VkBaseInStructure *)current;
      	current = current->pNext;
	}

	return unlinked;
}

static std::vector<const VkBaseInStructure *> get_from_chain(VkBaseInStructure *info, std::vector<VkStructureType> types) {
    const VkBaseInStructure *current = (VkBaseInStructure *)info->pNext;
    std::vector<const VkBaseInStructure *> requested;

    while (current != nullptr) {
        auto it = std::find(types.begin(), types.end(), current->sType);
        if (it != types.end())
            requested.push_back(current);

        current = current->pNext;
    }

    return requested;
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_CreateInstance(const VkInstanceCreateInfo *pCreateInfo,
						const VkAllocationCallbacks *pAllocator,
						VkInstance *pInstance)
{	
	Logger::log("trace", "Calling vkCreateInstance");
	
	VkLayerInstanceCreateInfo *layerCreateInfo = (VkLayerInstanceCreateInfo *)pCreateInfo->pNext;
	VkResult result;
	VkInstanceCreateInfo createInfo = *pCreateInfo;
	
    while (layerCreateInfo && (layerCreateInfo->sType != VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO ||
    						   layerCreateInfo->function != VK_LAYER_LINK_INFO)) 
    {
    	layerCreateInfo = (VkLayerInstanceCreateInfo *)layerCreateInfo->pNext;
    }

    if (!layerCreateInfo) {
    	Logger::log("error", "Failed to query layerCreateInfo");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    
    PFN_vkGetInstanceProcAddr gip = layerCreateInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr;
	layerCreateInfo->u.pLayerInfo = layerCreateInfo->u.pLayerInfo->pNext;

	std::vector<const char *> enabledExtensions;
	if (!createInfo.ppEnabledExtensionNames) {
		enabledExtensions.reserve(1);
	}
	else {
		enabledExtensions.reserve(createInfo.enabledExtensionCount + 1);
		enabledExtensions.insert(enabledExtensions.end(), createInfo.ppEnabledExtensionNames, createInfo.ppEnabledExtensionNames + createInfo.enabledExtensionCount);
	}

	enabledExtensions.push_back(VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME);
	enabledExtensions.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
	
	createInfo.enabledExtensionCount = enabledExtensions.size();
	createInfo.ppEnabledExtensionNames = enabledExtensions.data();

    PFN_vkCreateInstance createInstance = (PFN_vkCreateInstance)gip(VK_NULL_HANDLE, "vkCreateInstance");
    result = createInstance(&createInfo, pAllocator, pInstance);

    if (result != VK_SUCCESS) {
    	Logger::log("error", "Failed to create instance, res %d", result);
    	return result;
    }

    Logger::log("info", "Created instance %p", *pInstance);

    VkLayerInstanceDispatchTable table;
    table.GetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)gip(*pInstance, "vkGetInstanceProcAddr");
    table.DestroyInstance = (PFN_vkDestroyInstance)gip(*pInstance, "vkDestroyInstance");
    table.GetPhysicalDeviceMemoryProperties = (PFN_vkGetPhysicalDeviceMemoryProperties)gip(*pInstance, "vkGetPhysicalDeviceMemoryProperties");
    table.EnumerateDeviceExtensionProperties = (PFN_vkEnumerateDeviceExtensionProperties)gip(*pInstance, "vkEnumerateDeviceExtensionProperties");

    auto instance = std::make_shared<struct instance>();
    instance->table = table;
    instance->handle = *pInstance;

	{
		scoped_lock l(global_lock);
    	instanceMap[GetKey(*pInstance)] = instance;
	}
	
    return VK_SUCCESS;
}

VK_LAYER_EXPORT void VKAPI_CALL
DisplayX_DestroyInstance(VkInstance instance, 
						 const VkAllocationCallbacks *pAllocator)
{
	Logger::log("trace", "Calling vkDestroyInstance");

	if (!instance)
		return;

	scoped_lock l(global_lock);

	Logger::log("info", "Destroying instance %p", instance);

	auto inst = getInstance(GetKey(instance));
	if (!inst)
		return;

	instanceMap.erase(GetKey(instance));
	inst->table.DestroyInstance(instance, pAllocator);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_CreateDevice(VkPhysicalDevice physicalDevice,
					  const VkDeviceCreateInfo *pCreateInfo,
					  const VkAllocationCallbacks *pAllocator,
					  VkDevice *pDevice)
{
	Logger::log("trace", "Calling vkCreateDevice");
	  
	VkResult result;
	VkLayerDeviceCreateInfo *layerCreateInfo = (VkLayerDeviceCreateInfo *)pCreateInfo->pNext;
	VkDeviceCreateInfo createInfo = *pCreateInfo;

	while (layerCreateInfo && (layerCreateInfo->sType != VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO ||
							   layerCreateInfo->function != VK_LAYER_LINK_INFO))
	{
		layerCreateInfo = (VkLayerDeviceCreateInfo *)layerCreateInfo->pNext;
	}

	if (layerCreateInfo == NULL) {
		Logger::log("error", "Failed to query layerCreateInfo");
		return VK_ERROR_INITIALIZATION_FAILED;
	}

	PFN_vkGetInstanceProcAddr gipa = layerCreateInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = layerCreateInfo->u.pLayerInfo->pfnNextGetDeviceProcAddr;
	layerCreateInfo->u.pLayerInfo = layerCreateInfo->u.pLayerInfo->pNext;

    auto inst = instanceMap[GetKey(physicalDevice)];
    if (!inst) {
    	Logger::log("error", "Failed to query instance");
    	return VK_ERROR_INITIALIZATION_FAILED;
    }
    	
    std::vector<const char *> enabledExtensions;
    if (!createInfo.ppEnabledExtensionNames) {
    	enabledExtensions.reserve(3);
    }
    else {
    	enabledExtensions.reserve(createInfo.enabledExtensionCount + 3);
    	enabledExtensions.insert(enabledExtensions.end(), createInfo.ppEnabledExtensionNames, createInfo.ppEnabledExtensionNames + createInfo.enabledExtensionCount);
    }

    enabledExtensions.push_back(VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
    enabledExtensions.push_back(VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME);
    enabledExtensions.push_back(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
    
    createInfo.enabledExtensionCount = enabledExtensions.size();
    createInfo.ppEnabledExtensionNames = enabledExtensions.data();

    std::vector<VkDeviceQueueCreateInfo> queueInfos(createInfo.pQueueCreateInfos, createInfo.pQueueCreateInfos + createInfo.queueCreateInfoCount);
    std::vector<float> queuePriorities(createInfo.pQueueCreateInfos[0].pQueuePriorities, createInfo.pQueueCreateInfos->pQueuePriorities + createInfo.pQueueCreateInfos[0].queueCount);

    auto family = queueInfos[0].queueFamilyIndex;
    auto count = queueInfos[0].queueCount;

    queueInfos[0].queueCount = count + 1;
    queuePriorities.push_back(1.0f);

    queueInfos[0].pQueuePriorities = queuePriorities.data();
    createInfo.pQueueCreateInfos = queueInfos.data();

    PFN_vkCreateDevice createDevice = (PFN_vkCreateDevice)gipa(inst->handle, "vkCreateDevice");
    result = createDevice(physicalDevice, &createInfo, pAllocator, pDevice);

    if (result != VK_SUCCESS) {
    	Logger::log("error", "Failed to create device, result %d", result);
    	return result;
    }

    Logger::log("info", "Created device %p", *pDevice);

    VkLayerDispatchTable table;
    table.GetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)gdpa(*pDevice, "vkGetDeviceProcAddr");
    table.CreateImage = (PFN_vkCreateImage)gdpa(*pDevice, "vkCreateImage");
    table.CreateImageView = (PFN_vkCreateImageView)gdpa(*pDevice, "vkCreateImageView");
    table.AllocateMemory = (PFN_vkAllocateMemory)gdpa(*pDevice, "vkAllocateMemory");
    table.BindImageMemory = (PFN_vkBindImageMemory)gdpa(*pDevice, "vkBindImageMemory");
    table.GetAndroidHardwareBufferPropertiesANDROID = (PFN_vkGetAndroidHardwareBufferPropertiesANDROID)gdpa(*pDevice, "vkGetAndroidHardwareBufferPropertiesANDROID");
    table.GetImageMemoryRequirements = (PFN_vkGetImageMemoryRequirements)gdpa(*pDevice, "vkGetImageMemoryRequirements");
    table.QueueSubmit2 = (PFN_vkQueueSubmit2)gdpa(*pDevice, "vkQueueSubmit2");
    table.DeviceWaitIdle = (PFN_vkDeviceWaitIdle)gdpa(*pDevice, "vkDeviceWaitIdle");
    table.DestroyImage = (PFN_vkDestroyImage)gdpa(*pDevice, "vkDestroyImage");
    table.FreeMemory = (PFN_vkFreeMemory)gdpa(*pDevice, "vkFreeMemory");
    table.CreateFence = (PFN_vkCreateFence)gdpa(*pDevice, "vkCreateFence");
    table.AllocateCommandBuffers = (PFN_vkAllocateCommandBuffers)gdpa(*pDevice, "vkAllocateCommandBuffers");
    table.BeginCommandBuffer = (PFN_vkBeginCommandBuffer)gdpa(*pDevice, "vkBeginCommandBuffer");
    table.EndCommandBuffer = (PFN_vkEndCommandBuffer)gdpa(*pDevice, "vkEndCommandBuffer");
    table.ResetCommandBuffer = (PFN_vkResetCommandBuffer)gdpa(*pDevice, "vkResetCommandBuffer");
    table.CreateCommandPool = (PFN_vkCreateCommandPool)gdpa(*pDevice, "vkCreateCommandPool");
    table.DestroyCommandPool = (PFN_vkDestroyCommandPool)gdpa(*pDevice, "vkDestroyCommandPool");
    table.FreeCommandBuffers = (PFN_vkFreeCommandBuffers)gdpa(*pDevice, "vkFreeCommandBuffers");
    table.CmdPipelineBarrier = (PFN_vkCmdPipelineBarrier)gdpa(*pDevice, "vkCmdPipelineBarrier");
    table.CmdBlitImage = (PFN_vkCmdBlitImage)gdpa(*pDevice, "vkCmdBlitImage");
    table.CreateSemaphore = (PFN_vkCreateSemaphore)gdpa(*pDevice, "vkCreateSemaphore");
    table.DestroySemaphore = (PFN_vkDestroySemaphore)gdpa(*pDevice, "vkDestroySemaphore");
    table.GetSemaphoreFdKHR = (PFN_vkGetSemaphoreFdKHR)gdpa(*pDevice, "vkGetSemaphoreFdKHR");
    table.WaitForFences = (PFN_vkWaitForFences)gdpa(*pDevice, "vkWaitForFences");
    table.ResetFences = (PFN_vkResetFences)gdpa(*pDevice, "vkResetFences");
    table.DestroyFence = (PFN_vkDestroyFence)gdpa(*pDevice, "vkDestroyFence");
    table.GetFenceFdKHR = (PFN_vkGetFenceFdKHR)gdpa(*pDevice, "vkGetFenceFdKHR");
    table.ImportFenceFdKHR = (PFN_vkImportFenceFdKHR)gdpa(*pDevice, "vkImportFenceFdKHR");
    table.WaitForPresentKHR = (PFN_vkWaitForPresentKHR)gdpa(*pDevice, "vkWaitForPresentKHR");
    table.QueueSubmit = (PFN_vkQueueSubmit)gdpa(*pDevice, "vkQueueSubmit");
    table.GetDeviceQueue = (PFN_vkGetDeviceQueue)gdpa(*pDevice, "vkGetDeviceQueue");
    table.GetDeviceQueue2 = (PFN_vkGetDeviceQueue2)gdpa(*pDevice, "vkGetDeviceQueue2");
    table.DestroyDevice = (PFN_vkDestroyDevice)gdpa(*pDevice, "vkDestroyDevice");

    auto device = std::make_shared<struct device>();
    device->handle = *pDevice;
    device->physical = physicalDevice;
    device->table = table;

    auto queue = std::make_shared<struct queue>();
    queue->device = device;
    table.GetDeviceQueue(*pDevice, family, count, &queue->handle);

    device->queue = queue;

	{
		scoped_lock l(global_lock);
    	deviceMap[GetKey(*pDevice)] = device;
	}
	
	return VK_SUCCESS;
}

VK_LAYER_EXPORT void VKAPI_CALL
DisplayX_GetDeviceQueue(VkDevice device,
						uint32_t queueFamilyIndex,
						uint32_t queueIndex,
						VkQueue *pQueue)
{
	Logger::log("trace", "Calling vkGetDeviceQueue");
	  
	auto dev = getDevice(GetKey(device));
	if (!dev)
		return;
		
	dev->table.GetDeviceQueue(device, queueFamilyIndex, queueIndex, pQueue);
	
	auto queue = std::make_shared<struct queue>();
	queue->device = dev;
	queue->handle = *pQueue;
	      
	{
		scoped_lock l(global_lock);
		queueMap[*pQueue] = queue;
		dev->queueList.push_back(queue);
	}
}

VK_LAYER_EXPORT void VKAPI_CALL
DisplayX_GetDeviceQueue2(VkDevice device,
						 const VkDeviceQueueInfo2* pQueueInfo,
						 VkQueue *pQueue)
{
	Logger::log("trace", "Calling vkGetDeviceQueue2");
	  
	auto dev = getDevice(GetKey(device));
	if (!dev)
		return;
		
	dev->table.GetDeviceQueue2(device, pQueueInfo, pQueue);
	
	auto queue = std::make_shared<struct queue>();
    queue->device = dev;
    queue->handle = *pQueue;
    
    {
    	scoped_lock l(global_lock);
     	queueMap[*pQueue] = queue;
     	dev->queueList.push_back(queue);
     }
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_CreateSemaphore(VkDevice device,
						 const VkSemaphoreCreateInfo* pCreateInfo,
    					 const VkAllocationCallbacks* pAllocator,
    					 VkSemaphore* pSemaphore)
{
	Logger::log("trace", "vkCreateSemaphore");
	VkResult result;
	const VkExportSemaphoreCreateInfo *pExportInfo = nullptr;
	
	auto dev = getDevice(GetKey(device));
	if (!dev)
		return VK_ERROR_INITIALIZATION_FAILED;

	VkSemaphoreCreateInfo createInfo = *pCreateInfo;

	auto unlink = unlink_from_chain((VkBaseInStructure *)&createInfo, { VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO });
	if (unlink.size() > 0)
		pExportInfo = reinterpret_cast<const VkExportSemaphoreCreateInfo *>(unlink[0]);
    
	VkExportSemaphoreCreateInfo exportInfo{};
	exportInfo.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
	exportInfo.pNext = pCreateInfo->pNext;
	exportInfo.handleTypes = pExportInfo ? pExportInfo->handleTypes | VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT : VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;

	createInfo.pNext = &exportInfo;

	result = dev->table.CreateSemaphore(device, &createInfo, pAllocator, pSemaphore);
	if (result != VK_SUCCESS) {
		Logger::log("error", "Failed to create semaphore, result %d", result);
		return result;
	}

	auto semaphore = std::make_shared<struct semaphore>();
	semaphore->handle = *pSemaphore;

	{
		scoped_lock l(global_lock);
		semaphoreMap[*pSemaphore] = semaphore;
	}

	return VK_SUCCESS;
}

VK_LAYER_EXPORT void VKAPI_CALL
DisplayX_DestroySemaphore(VkDevice device,
    					  VkSemaphore semaphore,
    					  const VkAllocationCallbacks* pAllocator)
{
	Logger::log("trace", "vkDestroySemaphore");
	
	auto dev = getDevice(device);
	if (!dev || !semaphore)
		return;

	scoped_lock l(global_lock);

	semaphoreMap.erase(semaphore);
	dev->table.DestroySemaphore(device, semaphore, pAllocator);
}

static void
x11_set_string_property(xcb_connection_t *conn,
                        xcb_window_t window,
                        const char *name,
                        const char *value)
{
	xcb_intern_atom_cookie_t atom_cookie;
	xcb_intern_atom_reply_t *atom_reply;

	atom_cookie = xcb_intern_atom(conn, 0, strlen(name), name);
	atom_reply = xcb_intern_atom_reply(conn, atom_cookie, NULL);

	if (atom_reply) {
    	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, window, atom_reply->atom, XCB_ATOM_STRING, 8, strlen(value), value); 	
    	xcb_flush(conn);
	}
}

const std::vector<VkSurfaceFormatKHR> supportedFormats = {
	{ .format = VK_FORMAT_R8G8B8A8_UNORM, .colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
	{ .format = VK_FORMAT_B8G8R8A8_UNORM, .colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
	{ .format = VK_FORMAT_R8G8B8A8_SRGB, .colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
	{ .format = VK_FORMAT_B8G8R8A8_SRGB, .colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
	{ .format = VK_FORMAT_R16G16B16A16_SFLOAT, .colorSpace = VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT },
	{ .format = VK_FORMAT_A2B10G10R10_UNORM_PACK32, .colorSpace = VK_COLOR_SPACE_HDR10_ST2084_EXT }
	
};

const std::vector<VkPresentModeKHR> supportedPresentModes = {
	VK_PRESENT_MODE_MAILBOX_KHR,
	VK_PRESENT_MODE_FIFO_KHR
};

static int get_min_image_count_for_present_mode(VkPresentModeKHR presentMode) {
	switch (presentMode) {
		case VK_PRESENT_MODE_FIFO_KHR:
			return 2;
		case VK_PRESENT_MODE_MAILBOX_KHR:
			return 3;
		default:
			return 3;
	}
}

VK_LAYER_EXPORT VkResult VKAPI_CALL 
DisplayX_CreateXcbSurfaceKHR(VkInstance instance,
    						 const VkXcbSurfaceCreateInfoKHR* pCreateInfo,
    						 const VkAllocationCallbacks* pAllocator,
    						 VkSurfaceKHR* pSurface)
{
	Logger::log("trace","Calling vkCreateXcbSurfaceKHR");

	struct fake_surface *fake_surf = new struct fake_surface;
    fake_surf->conn = pCreateInfo->connection;
    fake_surf->window = pCreateInfo->window;
    fake_surf->instance = instance;
    fake_surf->displayx_server_fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
	      
	struct sockaddr_un addr{};
	addr.sun_family = AF_UNIX;
	const char *sock_name = "displayx";
	size_t name_len = strlen(sock_name);
	memcpy(addr.sun_path + 1, sock_name, name_len);
	addr.sun_path[0] = '\0';
	socklen_t len = offsetof(struct sockaddr_un, sun_path) + 1 + name_len;
	int res = connect(fake_surf->displayx_server_fd, (struct sockaddr *)&addr, len);
	if (res == -1) {
		Logger::log("error", "Failed to connect to DisplayX server, res %d", res);
		return VK_ERROR_INITIALIZATION_FAILED;
	}

	struct epoll_event event{};
	
	event.data.fd = fake_surf->displayx_server_fd;
	event.events = EPOLLIN;
	epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fake_surf->displayx_server_fd, &event);

	const char *displayx_surface_format = getenv("DISPLAYX_SURFACE_FORMAT");
	for (auto format : supportedFormats) {
		if (displayx_surface_format && !strcmp(displayx_surface_format, "rgba8") && (format.format == VK_FORMAT_B8G8R8A8_UNORM || format.format == VK_FORMAT_B8G8R8A8_SRGB))
			continue;
			
		if (displayx_surface_format && !strcmp(displayx_surface_format, "bgra8") && (format.format == VK_FORMAT_R8G8B8A8_UNORM || format.format == VK_FORMAT_R8G8B8A8_SRGB))
			continue;

		fake_surf->formats.push_back(format);
	}

	const char *displayx_present_mode = getenv("DISPLAYX_PRESENT_MODE");
	if (!displayx_present_mode)
		displayx_present_mode = "auto";

	for (auto mode : supportedPresentModes) {
		if (mode == VK_PRESENT_MODE_MAILBOX_KHR && !strcmp(displayx_present_mode, "fifo"))
			continue;

		 if (mode == VK_PRESENT_MODE_FIFO_KHR && !strcmp(displayx_present_mode, "mailbox"))
		 	continue;

		 fake_surf->presentModes.push_back(mode);
	}

	fake_surf->displayx_present_mode = displayx_present_mode;
	fake_surf->minImageCount = get_min_image_count_for_present_mode(fake_surf->presentModes[0]);

	*pSurface = VK_WRAP_NON_DISPATCHABLE_HANDLE(VkSurfaceKHR, fake_surf);

	Logger::log("info", "Created surface %p", pSurface);

	x11_set_string_property(fake_surf->conn, fake_surf->window, "_MESA_DRV", "0");
	
	return VK_SUCCESS;
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_CreateXlibSurfaceKHR(VkInstance instance,
							  const VkXlibSurfaceCreateInfoKHR *pCreateInfo,
							  const VkAllocationCallbacks* pAllocator,
						 	  VkSurfaceKHR *pSurface)
{
	Logger::log("trace", "Calling vkCreateXlibSurfaceKHR");

	struct fake_surface *fake_surf = new struct fake_surface;
	fake_surf->conn = XGetXCBConnection(pCreateInfo->dpy);
	fake_surf->window = pCreateInfo->window;
	fake_surf->instance = instance;
	fake_surf->displayx_server_fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);

	struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const char *sock_name = "displayx";
    size_t name_len = strlen(sock_name);
    memcpy(addr.sun_path + 1, sock_name, name_len);
    addr.sun_path[0] = '\0';
    socklen_t len = offsetof(struct sockaddr_un, sun_path) + 1 + name_len;
    int res = connect(fake_surf->displayx_server_fd, (struct sockaddr *)&addr, len);
    if (res == -1) {
    	Logger::log("error", "Failed to connect to DisplayX server, res %d", res);
        return VK_ERROR_INITIALIZATION_FAILED;
    }

	struct epoll_event event{};

	event.data.fd = fake_surf->displayx_server_fd;
    event.events = EPOLLIN;
    epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fake_surf->displayx_server_fd, &event);

	const char *displayx_surface_format = getenv("DISPLAYX_SURFACE_FORMAT");
	for (auto format : supportedFormats) {
		if (displayx_surface_format && !strcmp(displayx_surface_format, "rgba8") && (format.format == VK_FORMAT_B8G8R8A8_UNORM || format.format == VK_FORMAT_B8G8R8A8_SRGB))
			continue;

		if (displayx_surface_format && !strcmp(displayx_surface_format, "bgra8") && (format.format == VK_FORMAT_R8G8B8A8_UNORM || format.format == VK_FORMAT_R8G8B8A8_SRGB))
			continue;

		fake_surf->formats.push_back(format);
    }

	const char *displayx_present_mode = getenv("DISPLAYX_PRESENT_MODE");
	if (!displayx_present_mode)
		displayx_present_mode = "auto";

	for (auto mode : supportedPresentModes) {
		if (mode == VK_PRESENT_MODE_MAILBOX_KHR && !strcmp(displayx_present_mode, "fifo"))
			continue;

		if (mode == VK_PRESENT_MODE_FIFO_KHR && !strcmp(displayx_present_mode, "mailbox"))
			continue;

		fake_surf->presentModes.push_back(mode);
	}

	fake_surf->displayx_present_mode = displayx_present_mode;
	fake_surf->minImageCount = get_min_image_count_for_present_mode(fake_surf->presentModes[0]);

	*pSurface = VK_WRAP_NON_DISPATCHABLE_HANDLE(VkSurfaceKHR, fake_surf);

	Logger::log("info", "Created surface %p", pSurface);
	
	x11_set_string_property(fake_surf->conn, fake_surf->window, "_MESA_DRV", "0");
	
	return VK_SUCCESS;
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_GetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice physicalDevice,
    										uint32_t queueFamilyIndex,
    										VkSurfaceKHR surface,
    										VkBool32* pSupported)
    										   
{
	Logger::log("trace", "Calling vkGetPhysicalDeviceSurfaceSupportKHR");

	VK_UNWRAP_NON_DISPATCHABLE_HANDLE(surface, struct fake_surface, fake_surface)
	if (!fake_surface)
		return VK_ERROR_INITIALIZATION_FAILED;
	
	*pSupported = VK_TRUE;

	return VK_SUCCESS;	
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_GetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice physicalDevice,
												 VkSurfaceKHR surface,
    											 VkSurfaceCapabilitiesKHR* pSurfaceCapabilities)
{
	Logger::log("trace", "Calling vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
	
	VK_UNWRAP_NON_DISPATCHABLE_HANDLE(surface, struct fake_surface, fake_surface)
	if (!fake_surface)
		return VK_ERROR_INITIALIZATION_FAILED;
	
	pSurfaceCapabilities->minImageCount = fake_surface->minImageCount;
	pSurfaceCapabilities->maxImageCount = 0;

	xcb_get_geometry_cookie_t geom_cookie = xcb_get_geometry(fake_surface->conn, fake_surface->window);
	xcb_get_geometry_reply_t *geom_rep = xcb_get_geometry_reply(fake_surface->conn, geom_cookie, nullptr);
	if (!geom_rep)
		return VK_ERROR_INITIALIZATION_FAILED;
	
	VkExtent2D extent = { .width = geom_rep->width, .height = geom_rep->height };
	pSurfaceCapabilities->currentExtent = extent;
	pSurfaceCapabilities->maxImageExtent = extent;
	pSurfaceCapabilities->minImageExtent = extent;
	
	pSurfaceCapabilities->maxImageArrayLayers = 1;
	pSurfaceCapabilities->supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
	pSurfaceCapabilities->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
	pSurfaceCapabilities->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	pSurfaceCapabilities->supportedUsageFlags = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

	free(geom_rep);

	return VK_SUCCESS;	
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_GetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice physicalDevice,
												  VkPhysicalDeviceSurfaceInfo2KHR *pInfo,
												  VkSurfaceCapabilities2KHR *pSurfaceCapabilities)
{
	Logger::log("trace", "Calling vkGetPhysicalDeviceSurfaceCapabilities2KHR");
	
	VK_UNWRAP_NON_DISPATCHABLE_HANDLE(pInfo->surface, struct fake_surface, fake_surface)
	if (!fake_surface)
		return VK_ERROR_INITIALIZATION_FAILED;

	pSurfaceCapabilities->surfaceCapabilities.minImageCount = fake_surface->minImageCount;
	pSurfaceCapabilities->surfaceCapabilities.maxImageCount = 0;

	xcb_get_geometry_cookie_t geom_cookie = xcb_get_geometry(fake_surface->conn, fake_surface->window);
	xcb_get_geometry_reply_t *geom_rep = xcb_get_geometry_reply(fake_surface->conn, geom_cookie, nullptr);
      if (!geom_rep)
          return VK_ERROR_INITIALIZATION_FAILED;

    VkExtent2D extent = { .width = geom_rep->width, .height = geom_rep->height };
	pSurfaceCapabilities->surfaceCapabilities.currentExtent = extent;
	pSurfaceCapabilities->surfaceCapabilities.maxImageExtent = extent;
	pSurfaceCapabilities->surfaceCapabilities.minImageExtent = extent;
	
	pSurfaceCapabilities->surfaceCapabilities.maxImageArrayLayers = 1;
	pSurfaceCapabilities->surfaceCapabilities.supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
	pSurfaceCapabilities->surfaceCapabilities.currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
	pSurfaceCapabilities->surfaceCapabilities.supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	pSurfaceCapabilities->surfaceCapabilities.supportedUsageFlags = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT; 

	free(geom_rep);

	return VK_SUCCESS;
}

VK_LAYER_EXPORT VkResult VKAPI_CALL 
DisplayX_GetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physicalDevice,
											VkSurfaceKHR surface,
    										uint32_t* pSurfaceFormatCount,
    										VkSurfaceFormatKHR* pSurfaceFormats)
{
	Logger::log("trace", "Calling vkGetPhysicalDeviceSurfaceFormatsKHR");

	VK_UNWRAP_NON_DISPATCHABLE_HANDLE(surface, struct fake_surface, fake_surface)
	if (!fake_surface)
		return VK_ERROR_INITIALIZATION_FAILED;
	
	if (pSurfaceFormats == nullptr) {
		*pSurfaceFormatCount = static_cast<uint32_t>(fake_surface->formats.size());
		return VK_SUCCESS;
	}

	auto count = *pSurfaceFormatCount > fake_surface->formats.size() ? fake_surface->formats.size() : *pSurfaceFormatCount;

	for (uint32_t i = 0; i < count; i++)
		pSurfaceFormats[i] = fake_surface->formats[i];

	*pSurfaceFormatCount = count;
	
	return *pSurfaceFormatCount < fake_surface->formats.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_GetPhysicalDeviceSurfaceFormats2KHR(VkPhysicalDevice physicalDevice,
											 VkPhysicalDeviceSurfaceInfo2KHR *pInfo,
											 uint32_t* pSurfaceFormatCount,
											 VkSurfaceFormat2KHR* pSurfaceFormats)
{
	Logger::log("trace", "Calling vkGetPhysicalDeviceSurfaceFormats2KHR");

	VK_UNWRAP_NON_DISPATCHABLE_HANDLE(pInfo->surface, struct fake_surface, fake_surface)
	if (!fake_surface)
		return VK_ERROR_INITIALIZATION_FAILED;
	
	if (pSurfaceFormats == nullptr) {
		*pSurfaceFormatCount = static_cast<uint32_t>(fake_surface->formats.size());
		return VK_SUCCESS;
	}

	auto count = *pSurfaceFormatCount > fake_surface->formats.size() ? fake_surface->formats.size() : *pSurfaceFormatCount;

	for (uint32_t i = 0; i < count; i++) {
		pSurfaceFormats[i].sType = VK_STRUCTURE_TYPE_SURFACE_FORMAT_2_KHR;
		pSurfaceFormats[i].surfaceFormat = fake_surface->formats[i];
	}

	*pSurfaceFormatCount = count;
	
	return *pSurfaceFormatCount < fake_surface->formats.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_GetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice physicalDevice,
												 VkSurfaceKHR surface,
												 uint32_t* pSurfacePresentModeCount,
												 VkPresentModeKHR* pPresentModes)
{
	Logger::log("trace", "Calling vkGetPhysicalDeviceSurfacePresentModesKHR");

	VK_UNWRAP_NON_DISPATCHABLE_HANDLE(surface, struct fake_surface, fake_surface)
	if (!fake_surface)
		return VK_ERROR_INITIALIZATION_FAILED;
	
	if (pPresentModes == nullptr) {
		*pSurfacePresentModeCount = static_cast<uint32_t>(fake_surface->presentModes.size());
		return VK_SUCCESS;
	}

	auto count = *pSurfacePresentModeCount > fake_surface->presentModes.size() ? fake_surface->presentModes.size() : *pSurfacePresentModeCount;

	for (uint32_t i = 0; i < count; i++)
		pPresentModes[i] = fake_surface->presentModes[i];

	*pSurfacePresentModeCount = count;
	
	return *pSurfacePresentModeCount < fake_surface->presentModes.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_GetPhysicalDeviceSurfacePresentModes2EXT(VkPhysicalDevice physicalDevice,
												  const VkPhysicalDeviceSurfaceInfo2KHR* pSurfaceInfo,
												  uint32_t* pPresentModeCount,
												  VkPresentModeKHR* pPresentModes)
{
	Logger::log("trace", "Calling vkGetPhysicalDeviceSurfacePresentModes2EXT");

   	VK_UNWRAP_NON_DISPATCHABLE_HANDLE(pSurfaceInfo->surface, struct fake_surface, fake_surface)
   	if (!fake_surface)
   		return VK_ERROR_INITIALIZATION_FAILED;

    if (pPresentModes == nullptr) {
    	*pPresentModeCount = static_cast<uint32_t>(fake_surface->presentModes.size());
        return VK_SUCCESS;
 	}

 	auto count = *pPresentModeCount > fake_surface->presentModes.size() ? fake_surface->presentModes.size() : *pPresentModeCount;
 	
	for (uint32_t i = 0; i < count; i++)
		pPresentModes[i] = fake_surface->presentModes[i];
		
 	*pPresentModeCount = count;
	
	return *pPresentModeCount < fake_surface->presentModes.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

VK_LAYER_EXPORT void VKAPI_CALL
DisplayX_DestroySurfaceKHR(VkInstance instance,
						   VkSurfaceKHR surface,
						   const VkAllocationCallbacks *pAllocator)
{
	Logger::log("trace", "Calling vkDestroySurfaceKHR");
	
	VK_UNWRAP_NON_DISPATCHABLE_HANDLE(surface, struct fake_surface, fake_surface)
	if (!fake_surface)
		return;

	scoped_lock l(global_lock);

	Logger::log("info", "Destroying surface %p", fake_surface);

	shutdown(fake_surface->displayx_server_fd, SHUT_WR);
	delete fake_surface;
}

static uint32_t pick_memory_index(VkInstance instance, VkPhysicalDevice physical, uint32_t memoryBits) {
	VkPhysicalDeviceMemoryProperties memoryProps{};
	uint32_t idx;

	auto inst = getInstance(GetKey(instance));
	if (!inst)
		return UINT32_MAX;
		
	inst->table.GetPhysicalDeviceMemoryProperties(physical, &memoryProps);
	
	for (idx = 0; idx < memoryProps.memoryTypeCount; idx++) {
		if (memoryBits & (1u << idx))
	    	return idx;
	}

	return UINT32_MAX;
}

static int to_ahardwarebuffer_format(uint32_t format) {
	switch (format) {
    	case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB:
            return AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_R8G8B8A8_UNORM:
            return AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        	return AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM;
        case VK_FORMAT_R16G16B16A16_SFLOAT:
        	return AHARDWAREBUFFER_FORMAT_R16G16B16A16_FLOAT;
        default:
            return AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    }
}

VK_LAYER_EXPORT void VKAPI_CALL
DisplayX_SetHdrMetadataEXT(VkDevice device,
						   uint32_t swapchainCount,
						   const VkSwapchainKHR *pSwapchains,
						   const VkHdrMetadataEXT *pMetadata)
{
	Logger::log("trace", "vkSetHdrMetadataEXT");
	
	int ret;

	for (uint32_t i = 0; i < swapchainCount; i++) {
		VK_UNWRAP_NON_DISPATCHABLE_HANDLE(pSwapchains[i], struct fake_swapchain, fake_swapchain)
		if (!fake_swapchain)
			continue;

		char buf[64];

		int requestCode = DisplayXCodes::HDR_METADATA;
		memcpy(buf, &requestCode, 4);
		memcpy(buf + 4, &fake_swapchain->id, 1);

		size_t offset = 5;
		
#define SERIALIZE_METADATA(param) \
	memcpy(buf + offset, param, sizeof(float)); \
	offset += sizeof(float);
	
		SERIALIZE_METADATA(&pMetadata->displayPrimaryRed.x);
		SERIALIZE_METADATA(&pMetadata->displayPrimaryRed.y);
		SERIALIZE_METADATA(&pMetadata->displayPrimaryGreen.x);
		SERIALIZE_METADATA(&pMetadata->displayPrimaryGreen.y);
		SERIALIZE_METADATA(&pMetadata->displayPrimaryBlue.x);
		SERIALIZE_METADATA(&pMetadata->displayPrimaryBlue.y);
		SERIALIZE_METADATA(&pMetadata->whitePoint.x);
		SERIALIZE_METADATA(&pMetadata->whitePoint.y);
		SERIALIZE_METADATA(&pMetadata->maxLuminance);
		SERIALIZE_METADATA(&pMetadata->minLuminance);
		SERIALIZE_METADATA(&pMetadata->maxContentLightLevel);
		SERIALIZE_METADATA(&pMetadata->maxFrameAverageLightLevel);
		
#undef SERIALIZE_METADATA		

		ret = writeRequest(fake_swapchain->surface->displayx_server_fd, buf, 53);
		if (ret < 0)
			return;
	}
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_CreateSwapchainKHR(VkDevice device,
							const VkSwapchainCreateInfoKHR *pCreateInfo,
							const VkAllocationCallbacks *pAllocator,
							VkSwapchainKHR *pSwapchain)
{
	Logger::log("trace", "Calling vkCreateSwapchainKHR");

	VK_UNWRAP_NON_DISPATCHABLE_HANDLE(pCreateInfo->surface, struct fake_surface , fake_surface);

	auto dev = getDevice(GetKey(device));
	if (!dev || !fake_surface)
		return VK_ERROR_INITIALIZATION_FAILED;
		
	VkLayerDispatchTable table = dev->table;
	
	struct fake_swapchain *swapchain = new struct fake_swapchain;
	if (!swapchain)
		return VK_ERROR_OUT_OF_HOST_MEMORY;

	if (fake_surface->displayx_present_mode == "auto") {
		if (pCreateInfo->presentMode == VK_PRESENT_MODE_FIFO_RELAXED_KHR || pCreateInfo->presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR)
			swapchain->presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
		else
			swapchain->presentMode = pCreateInfo->presentMode;

		swapchain->imageCount = get_min_image_count_for_present_mode(static_cast<VkPresentModeKHR>(swapchain->presentMode)) + 1;
	}
	else {
		swapchain->presentMode = fake_surface->presentModes[0];
		swapchain->imageCount = fake_surface->minImageCount + 1;
	}
	
	swapchain->format = pCreateInfo->imageFormat;
	swapchain->colorSpace = pCreateInfo->imageColorSpace;
	swapchain->width = pCreateInfo->imageExtent.width;
	swapchain->height = pCreateInfo->imageExtent.height;
	swapchain->device = dev;
	swapchain->surface = fake_surface;
	swapchain->currentImage = 0;
	swapchain->id = id.generate();
	swapchain->presentId = 0;
	swapchain->valid = true;

	swapchain->images.resize(swapchain->imageCount);

	uint32_t requestCode = DisplayXCodes::CREATE_SWAPCHAIN;
	char buf[32];
	
	memcpy(buf, &requestCode, 4);
	memcpy(buf + 4, &swapchain->id, 1);
	memcpy(buf + 5, &swapchain->imageCount, 4);
	memcpy(buf + 9, &fake_surface->window, 4);
	memcpy(buf + 13, &swapchain->presentMode, 4);
	memcpy(buf + 17, &swapchain->format, 4);
	memcpy(buf + 21, &swapchain->colorSpace, 4);

	int res = writeRequest(fake_surface->displayx_server_fd, buf, 25);
	if (res < 0)
    	return VK_ERROR_INITIALIZATION_FAILED;
	
	for (uint32_t index = 0; index < swapchain->imageCount; index++) {
		VkResult result;
		int ret;
		
		auto fake_image = std::make_shared<struct fake_swapchain_image>();
		fake_image->width = swapchain->width;
		fake_image->height = swapchain->height;
		fake_image->available = true;

		AHardwareBuffer_Desc desc{};
		desc.width = swapchain->width;
		desc.height = swapchain->height;
		desc.format = to_ahardwarebuffer_format(swapchain->format);
		desc.layers = 1;
		desc.usage = AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY |
		             AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
		             AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
		             AHARDWAREBUFFER_USAGE_CPU_READ_RARELY |
		             AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
		
		ret = AHardwareBuffer_allocate(&desc, &fake_image->ahb);
		if (ret != 0)
			return VK_ERROR_OUT_OF_HOST_MEMORY;

		VkAndroidHardwareBufferFormatPropertiesANDROID ahbFormatProps{};
		ahbFormatProps.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
		ahbFormatProps.pNext = nullptr;
		
		VkAndroidHardwareBufferPropertiesANDROID ahbProps{};
		ahbProps.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
		ahbProps.pNext = &ahbFormatProps;
		table.GetAndroidHardwareBufferPropertiesANDROID(device, fake_image->ahb, &ahbProps);

		VkExternalMemoryImageCreateInfo externalCreateInfo{};
		externalCreateInfo.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
		externalCreateInfo.pNext = nullptr;
		externalCreateInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;

		VkImageCreateInfo createInfo{};
		createInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		createInfo.pNext = &externalCreateInfo;

		if (pCreateInfo->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR)
			createInfo.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
		
		createInfo.imageType = VK_IMAGE_TYPE_2D;
		createInfo.format = pCreateInfo->imageFormat;
		createInfo.extent = {pCreateInfo->imageExtent.width, pCreateInfo->imageExtent.height, 1};
		createInfo.mipLevels = 1;
		createInfo.arrayLayers = 1;
		createInfo.samples = VK_SAMPLE_COUNT_1_BIT;
		createInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
		createInfo.usage = pCreateInfo->imageUsage;
		createInfo.sharingMode = pCreateInfo->imageSharingMode;	
		createInfo.queueFamilyIndexCount = pCreateInfo->queueFamilyIndexCount;
		createInfo.pQueueFamilyIndices = pCreateInfo->pQueueFamilyIndices;
		createInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

		Logger::log("info", "Creating swapchain image %d, width %d height %d format %d flags %d usage %d", index, 
			fake_image->width, fake_image->height, createInfo.format, createInfo.flags, createInfo.usage);

		result = table.CreateImage(device, &createInfo, nullptr, &fake_image->handle);
		if (result != VK_SUCCESS) {
			Logger::log("error", "Failed to create swapchain image, result %d", result);
			return result;
		}

		VkMemoryDedicatedAllocateInfo dedicatedAlloc{};
		dedicatedAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
		dedicatedAlloc.pNext = nullptr;
		dedicatedAlloc.image = fake_image->handle;
		dedicatedAlloc.buffer = nullptr;
		
		VkImportAndroidHardwareBufferInfoANDROID importAHB{};
		importAHB.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
		importAHB.pNext = &dedicatedAlloc;
		importAHB.buffer = fake_image->ahb;

		VkMemoryAllocateInfo allocateInfo{};
		allocateInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		allocateInfo.pNext = &importAHB;
		allocateInfo.allocationSize = ahbProps.allocationSize;
		allocateInfo.memoryTypeIndex = pick_memory_index(swapchain->surface->instance, dev->physical, ahbProps.memoryTypeBits);

		result = table.AllocateMemory(device, &allocateInfo, nullptr, &fake_image->memory);
		if (result != VK_SUCCESS) {
			Logger::log("error", "Failed to allocate swapchain image memory, result %d", result);
			return result;
		}
			
		result = table.BindImageMemory(device, fake_image->handle, fake_image->memory, 0);
		if (result != VK_SUCCESS)
			return result;

		ret = AHardwareBuffer_sendHandleToUnixSocket(fake_image->ahb, fake_surface->displayx_server_fd);
		if (ret != 0)
			return VK_ERROR_OUT_OF_HOST_MEMORY;
	
		swapchain->images[index] = fake_image;
	}

	*pSwapchain = VK_WRAP_NON_DISPATCHABLE_HANDLE(VkSwapchainKHR, swapchain);

	Logger::log("info", "Created swapchain %p", pSwapchain);

	{
		scoped_lock l(global_lock);
		swapchainMap[swapchain->id] = swapchain;
	}
	
	return VK_SUCCESS;
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_GetSwapchainImagesKHR(VkDevice device,
							   VkSwapchainKHR swapchain,
							   uint32_t* pSwapchainImageCount,
							   VkImage* pSwapchainImages)
{
	Logger::log("trace", "Calling vkGetSwapchainImagesKHR");
	
	VK_UNWRAP_NON_DISPATCHABLE_HANDLE(swapchain, struct fake_swapchain, fake_swapchain)

	if (!fake_swapchain || !pSwapchainImageCount)
		return VK_ERROR_INITIALIZATION_FAILED;
	
	if (pSwapchainImages == nullptr) {
		*pSwapchainImageCount = fake_swapchain->images.size();
		return VK_SUCCESS;
	}

	auto requested = *pSwapchainImageCount;
	auto count = (requested <= fake_swapchain->imageCount) ? requested : fake_swapchain->imageCount;
		
	for (uint32_t i = 0; i < count; i++) {
		pSwapchainImages[i] = fake_swapchain->images[i]->handle;
	}

	*pSwapchainImageCount = count;
	
	if (requested < fake_swapchain->imageCount)
		return VK_INCOMPLETE;

	return VK_SUCCESS;
}

static bool find_available_image(struct fake_swapchain *swapchain) {
	for (uint32_t i = 0; i < swapchain->imageCount; ++i) {
		auto index = (swapchain->currentImage + i) % swapchain->imageCount;
		auto &image = swapchain->images[index];

		if (image->available) {
			swapchain->currentImage = index;
			return true;
		}
	}

	return false;
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_AcquireNextImageKHR(VkDevice device,
							 VkSwapchainKHR swapchain,
						     uint64_t timeout,
							 VkSemaphore semaphore,
						     VkFence fence,
							 uint32_t *pImageIndex)
{
	Logger::log("trace", "Calling vkAcquireNextImageKHR");
	
	VK_UNWRAP_NON_DISPATCHABLE_HANDLE(swapchain, struct fake_swapchain, fake_swapchain)

	auto dev = getDevice(GetKey(device));
	if (!dev || !fake_swapchain)
		return VK_ERROR_INITIALIZATION_FAILED;

	if (!fake_swapchain->valid)
		return VK_ERROR_OUT_OF_DATE_KHR;
	
	{
		unique_lock lock(fake_swapchain->acquireMtx);

		if (fake_swapchain->presentMode == VK_PRESENT_MODE_FIFO_KHR) {
			if (timeout == UINT64_MAX) {
				fake_swapchain->acquireCv.wait(lock, [&] { return !fake_swapchain->valid || find_available_image(fake_swapchain); });
			}
			else {
				auto status = fake_swapchain->acquireCv.wait_for(lock, std::chrono::nanoseconds(timeout), [&] { return !fake_swapchain->valid || find_available_image(fake_swapchain); });
				if (!status) {
					Logger::log("error", "vkAcquireNextImageKHR has timed out");
					return VK_TIMEOUT;
				}
			}			
		}

		if (!fake_swapchain->valid)
			return VK_ERROR_OUT_OF_DATE_KHR;

		auto index = fake_swapchain->currentImage;
		fake_swapchain->images[index]->available = false;
		*pImageIndex = index;
		
		fake_swapchain->currentImage = (fake_swapchain->currentImage + 1) % fake_swapchain->imageCount;
	}

    if (fence != VK_NULL_HANDLE || semaphore != VK_NULL_HANDLE) {
    	scoped_lock l(global_lock);
        auto q = dev->queue;
        VkSubmitInfo submitInfo{};
        submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submitInfo.signalSemaphoreCount = (semaphore != VK_NULL_HANDLE) ? 1 : 0;
        submitInfo.pSignalSemaphores = (semaphore != VK_NULL_HANDLE) ? &semaphore : VK_NULL_HANDLE;
        dev->table.QueueSubmit(q->handle, 1, &submitInfo, fence);
    }

	
	return VK_SUCCESS;
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_AcquireNextImage2KHR(VkDevice device,
							  const VkAcquireNextImageInfoKHR* pAcquireInfo,
							  uint32_t *pImageIndex)
{
	Logger::log("trace", "Calling vkAcquireNextImage2KHR");
	
	VK_UNWRAP_NON_DISPATCHABLE_HANDLE(pAcquireInfo->swapchain, struct fake_swapchain, fake_swapchain)

	auto dev = getDevice(GetKey(device));
    if (!dev || !fake_swapchain) {
    	return VK_ERROR_INITIALIZATION_FAILED;
    }

    if (!fake_swapchain->valid) {
    	return VK_ERROR_OUT_OF_DATE_KHR;
    }
              
	{
  		unique_lock lock(fake_swapchain->acquireMtx);
 	    	
    	if (fake_swapchain->presentMode == VK_PRESENT_MODE_FIFO_KHR) {
        	auto timeout = pAcquireInfo->timeout;
        	
        	if (timeout == UINT64_MAX) {
            	fake_swapchain->acquireCv.wait(lock, [&] { return !fake_swapchain->valid || find_available_image(fake_swapchain); });
        	}
        	else {
            	auto status = fake_swapchain->acquireCv.wait_for(lock, std::chrono::nanoseconds(timeout), [&] { return !fake_swapchain->valid || find_available_image(fake_swapchain); });
            	if (!status) {
                	Logger::log("error", "vkAcquireNextImageKHR has timed out");
                	return VK_TIMEOUT;
            	}
        	}
    	}

		if (!fake_swapchain->valid)
        	return VK_ERROR_OUT_OF_DATE_KHR;

    	auto index = fake_swapchain->currentImage;
    	fake_swapchain->images[index]->available = false;
    	*pImageIndex = index;
    	
    	fake_swapchain->currentImage = (fake_swapchain->currentImage + 1) % fake_swapchain->imageCount;
	}

	if (pAcquireInfo->fence != VK_NULL_HANDLE || pAcquireInfo->semaphore != VK_NULL_HANDLE) {
    	auto q = dev->queue;
    	VkSubmitInfo submitInfo{};
    	submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    	submitInfo.signalSemaphoreCount = (pAcquireInfo->semaphore != VK_NULL_HANDLE) ? 1 : 0;
    	submitInfo.pSignalSemaphores = (pAcquireInfo->semaphore != VK_NULL_HANDLE) ? &pAcquireInfo->semaphore : VK_NULL_HANDLE;
    	dev->table.QueueSubmit(q->handle, 1, &submitInfo, pAcquireInfo->fence);
    }
	
	return VK_SUCCESS;
}

VK_LAYER_EXPORT void VKAPI_CALL
DisplayX_DestroySwapchainKHR(VkDevice device,
							 VkSwapchainKHR swapchain,
							 const VkAllocationCallbacks *pAllocator)
{
	Logger::log("trace", "Calling vkDestroySwapchainKHR");
	
	VK_UNWRAP_NON_DISPATCHABLE_HANDLE(swapchain, struct fake_swapchain, fake_swapchain)
	auto dev = getDevice(GetKey(device));
	
	if (!fake_swapchain || !dev)
		return;

	dev->table.DeviceWaitIdle(device);

	scoped_lock l(global_lock);

	Logger::log("info", "Destroying swapchain %p", fake_swapchain);
	
	for (uint32_t index = 0; index < fake_swapchain->images.size(); index++) {
		auto swapchain_image = fake_swapchain->images[index];
		dev->table.FreeMemory(device, swapchain_image->memory, nullptr);
		dev->table.DestroyImage(device, swapchain_image->handle, nullptr);
		AHardwareBuffer_release(swapchain_image->ahb);
	}

	fake_swapchain->images.clear();

	uint32_t requestCode = DisplayXCodes::DESTROY_SWAPCHAIN;
	char buf[32];

	memcpy(buf, &requestCode, 4);
	memcpy(buf + 4, &fake_swapchain->id, 1);
	writeRequest(fake_swapchain->surface->displayx_server_fd, buf, 5);

	swapchainMap.erase(fake_swapchain->id);
	
	id.destroy(fake_swapchain->id);

	delete fake_swapchain;
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_QueuePresentKHR(VkQueue queue,
						 const VkPresentInfoKHR *pPresentInfo)
{
	Logger::log("trace", "Calling vkQueuePresentKHR");
	const VkPresentIdKHR *pPresentId = nullptr;
	int sync_fd = -1;
	VkResult result;

	auto q = getQueue(queue);
	if (!q)
		return VK_ERROR_INITIALIZATION_FAILED;

	auto structs = get_from_chain((VkBaseInStructure *)pPresentInfo, { VK_STRUCTURE_TYPE_PRESENT_ID_KHR });
	if (structs.size() > 0)
		pPresentId = reinterpret_cast<const VkPresentIdKHR *>(structs[0]);

	if (pPresentInfo->waitSemaphoreCount > 0) {
		const char *name = "displayx";
			
		for (uint32_t i = 0; i < pPresentInfo->waitSemaphoreCount; i++) {
			int fd = -1;
				
			VkSemaphoreGetFdInfoKHR fdInfo{};
			fdInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
			fdInfo.pNext = nullptr;
			fdInfo.semaphore = pPresentInfo->pWaitSemaphores[i];
			fdInfo.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
				
			result = q->device->table.GetSemaphoreFdKHR(q->device->handle, &fdInfo, &fd);
			if (result != VK_SUCCESS) {                                                                                
				Logger::log("error", "Failed to extract semaphore payload, result %d", result);                        
				if (sync_fd >= 0)
					close(sync_fd);

				sync_fd = -1;
				break;
			}

			if (fd < 0)
				continue;

			if (sync_fd < 0) {
				sync_fd = fd;
				continue;
			}

			int next = sync_merge(name, sync_fd, fd);
				
			close(fd);
			close(sync_fd);

			sync_fd = next;
			if (sync_fd < 0)
				break;
		}
	}

	for (uint32_t i = 0; i < pPresentInfo->swapchainCount; i++) {
		VK_UNWRAP_NON_DISPATCHABLE_HANDLE(pPresentInfo->pSwapchains[i], struct fake_swapchain, fake_swapchain);
		if (!fake_swapchain)
			return VK_ERROR_OUT_OF_DATE_KHR;

		uint64_t present_id = UINT64_MAX;
		uint32_t index = pPresentInfo->pImageIndices[i];
		
		if (pPresentId)
			present_id = pPresentId->pPresentIds[i];

		uint32_t requestCode = DisplayXCodes::PRESENT;
		char buf[32];

		memcpy(buf, &requestCode, 4);
		memcpy(buf + 4, &fake_swapchain->id, 1);
		memcpy(buf + 5, &index, 4);
		memcpy(buf + 9, &present_id, 8);

		int res = writeAncillaryRequest(fake_swapchain->surface->displayx_server_fd, buf, 17, sync_fd);
		if (res < 0)
			return VK_ERROR_SURFACE_LOST_KHR;
	}

	if (sync_fd >= 0)
		close(sync_fd);
	
	return VK_SUCCESS;
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_WaitForPresentKHR(VkDevice device,
						   VkSwapchainKHR swapchain,
						   uint64_t presentId,
						   uint64_t timeout)
{
	Logger::log("trace", "Calling vkWaitForPresentKHR");
	VK_UNWRAP_NON_DISPATCHABLE_HANDLE(swapchain, struct fake_swapchain, fake_swapchain)
	if (!fake_swapchain)
		return VK_ERROR_INITIALIZATION_FAILED;

	if (!fake_swapchain->valid)
		return VK_ERROR_OUT_OF_DATE_KHR;

	if (fake_swapchain->presentId >= presentId || fake_swapchain->presentId == 0)
    	return VK_SUCCESS;
    
	unique_lock lock(fake_swapchain->presentMtx);
	
	if (timeout == UINT64_MAX) {
		fake_swapchain->presentCv.wait(lock, [&] { return !fake_swapchain->valid || fake_swapchain->presentId >= presentId; });
	}
	else {
		auto status = fake_swapchain->presentCv.wait_for(lock, std::chrono::nanoseconds(timeout), [&] { return !fake_swapchain->valid || fake_swapchain->presentId >= presentId; });
		if (!status) {
			Logger::log("error", "vkWaitForPresentKHR has timed out");
			return VK_TIMEOUT;
		}
	}

	if (fake_swapchain->presentId >= presentId)
        return VK_SUCCESS;

	lock.unlock();

	if (!fake_swapchain->valid)
		return VK_ERROR_OUT_OF_DATE_KHR;
	
	return VK_SUCCESS;
}

VK_LAYER_EXPORT void VKAPI_CALL
DisplayX_DestroyDevice(VkDevice device, 
					   const VkAllocationCallbacks *pAllocator)
{
	Logger::log("trace", "Calling vkDestroyDevice");

	auto dev = getDevice(GetKey(device));
	if (!device || !dev)
		return;

	scoped_lock l(global_lock);

	Logger::log("info", "Destroying device %p", device);

	dev->table.DeviceWaitIdle(device);
	
	for (const auto& queue : dev->queueList) {
		queueMap.erase(queue->handle);
	}
	dev->queueList.clear();
	
	deviceMap.erase(GetKey(device));
	dev->table.DestroyDevice(device, pAllocator);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_EnumerateInstanceLayerProperties(uint32_t *pPropertyCount,
                                          VkLayerProperties *pProperties)
{
	Logger::log("trace", "Calling vkEnumerateInstanceLayerProperties");
	
	if (pPropertyCount) 
		*pPropertyCount = 1;

	if (pProperties) {
		strcpy(pProperties->layerName, "VK_LAYER_DISPLAYX_display_x");
		strcpy(pProperties->description, "DisplayX, an implementation of Xlib/Xcb wsi for Android");
		pProperties->implementationVersion = 1;
		pProperties->specVersion = VK_API_VERSION_1_0;
	}

	return VK_SUCCESS;
}

VK_LAYER_EXPORT VkResult VKAPI_CALL 
DisplayX_EnumerateDeviceLayerProperties(VkPhysicalDevice physicalDevice, 
										uint32_t *pPropertyCount, 
										VkLayerProperties *pProperties)
{
	Logger::log("trace", "Calling vkEnumerateDeviceLayerProperties");
	
	return DisplayX_EnumerateInstanceLayerProperties(pPropertyCount, pProperties);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_EnumerateInstanceExtensionProperties(const char *pLayerName, 
											  uint32_t *pPropertyCount, 
											  VkExtensionProperties *pProperties)
{
	Logger::log("trace", "Calling vkEnumerateInstanceExtensionProperties");
	
	if (pLayerName == nullptr || strcmp(pLayerName, "VK_LAYER_DISPLAYX_display_x"))
		return VK_ERROR_LAYER_NOT_PRESENT;

	if (pPropertyCount) 
		*pPropertyCount = 2;

	if (pProperties) {
		strcpy(pProperties[0].extensionName, "VK_KHR_xcb_surface");
		pProperties[0].specVersion = 6;
		strcpy(pProperties[1].extensionName, "VK_KHR_xlib_surface");
		pProperties[1].specVersion = 6;
	}

	return VK_SUCCESS;
}

VK_LAYER_EXPORT VkResult VKAPI_CALL
DisplayX_EnumerateDeviceExtensionProperties(VkPhysicalDevice physicalDevice,
											const char *pLayerName,
                                            uint32_t *pPropertyCount,
                                            VkExtensionProperties *pProperties)
{
	Logger::log("trace", "Calling vkEnumerateDeviceExtensionProperties");
	
	if (pLayerName == nullptr || strcmp(pLayerName, "VK_LAYER_DISPLAYX_display_x")) {
		static int displayx_present_wait = -1;

		if (displayx_present_wait == -1)
			displayx_present_wait = getenv("DISPLAYX_PRESENT_WAIT") && atoi(getenv("DISPLAYX_PRESENT_WAIT"));
			
		if (physicalDevice == VK_NULL_HANDLE)
			return VK_SUCCESS;

		auto inst = getInstance(GetKey(physicalDevice));
		if (!inst)
			return VK_ERROR_INITIALIZATION_FAILED;
			
    	VkResult result = inst->table.EnumerateDeviceExtensionProperties(physicalDevice, pLayerName, pPropertyCount, pProperties);
    	if (result != VK_SUCCESS) {
    		Logger::log("error", "Failed to query device extensions, result %d", result);
    		return result;
    	}

    	if (pProperties) {
    		uint32_t writeIndex = 0;
    		
			for (uint32_t i = 0; i < *pPropertyCount; i++) {
				if (!strcmp(pProperties[i].extensionName, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)) {
					Logger::log("info", "Disabling extension VK_EXT_swapchain_maintenance1");
					continue;
				}
				if (!strcmp(pProperties[i].extensionName, VK_KHR_PRESENT_WAIT_EXTENSION_NAME) && !displayx_present_wait) {
					Logger::log("info", "Disabling extension VK_KHR_present_wait");
					continue;
				}
				if (!strcmp(pProperties[i].extensionName, VK_KHR_PRESENT_ID_EXTENSION_NAME) && !displayx_present_wait) {
					Logger::log("info", "Disabling extension VK_KHR_present_id");
					continue;
				}

				if (writeIndex != i)
					pProperties[writeIndex] = pProperties[i];

				writeIndex++;
			}

			*pPropertyCount = writeIndex;
    	}
    	
    	return VK_SUCCESS;
   	}

    if (pPropertyCount) 
    	*pPropertyCount = 2;

    if (pProperties) {
    	strcpy(pProperties[0].extensionName, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
    	pProperties[0].specVersion = 5;
    	strcpy(pProperties[1].extensionName, VK_EXT_HDR_METADATA_EXTENSION_NAME);
    	pProperties[1].specVersion = 3;
    }
    	
    return VK_SUCCESS;
}

VK_LAYER_EXPORT PFN_vkVoidFunction VKAPI_CALL
DisplayX_GetDeviceProcAddr(VkDevice device, 
						   const char *pName)
{	
	GETPROCADDR(GetDeviceProcAddr);
	GETPROCADDR(DestroyDevice);
	GETPROCADDR(CreateDevice);
	GETPROCADDR(CreateSemaphore);
	GETPROCADDR(DestroySemaphore);
	GETPROCADDR(EnumerateDeviceLayerProperties);
	GETPROCADDR(EnumerateDeviceExtensionProperties);
	GETPROCADDR(SetHdrMetadataEXT);
	GETPROCADDR(CreateSwapchainKHR);
	GETPROCADDR(DestroySwapchainKHR);
	GETPROCADDR(GetSwapchainImagesKHR);
	GETPROCADDR(AcquireNextImageKHR);
	GETPROCADDR(AcquireNextImage2KHR);
	GETPROCADDR(GetDeviceQueue);
	GETPROCADDR(GetDeviceQueue2);
	GETPROCADDR(QueuePresentKHR);
	GETPROCADDR(WaitForPresentKHR);

	{
		scoped_lock l(global_lock);
		auto dev = getDevice(GetKey(device));
		if (!dev)
			return nullptr;
			
		return dev->table.GetDeviceProcAddr(device, pName);
	}
}

VK_LAYER_EXPORT PFN_vkVoidFunction VKAPI_CALL
DisplayX_GetInstanceProcAddr(VkInstance instance, 
							 const char *pName)
{   
	GETPROCADDR(GetInstanceProcAddr);
	GETPROCADDR(CreateInstance);
	GETPROCADDR(DestroyInstance);
	GETPROCADDR(EnumerateInstanceLayerProperties);
	GETPROCADDR(EnumerateInstanceExtensionProperties);
	GETPROCADDR(EnumerateDeviceLayerProperties);
	GETPROCADDR(EnumerateDeviceExtensionProperties);
	GETPROCADDR(CreateDevice);
	GETPROCADDR(CreateXcbSurfaceKHR);
	GETPROCADDR(CreateXlibSurfaceKHR);
	GETPROCADDR(GetPhysicalDeviceSurfaceSupportKHR);
    GETPROCADDR(GetPhysicalDeviceSurfaceFormatsKHR);
    GETPROCADDR(GetPhysicalDeviceSurfaceFormats2KHR);
    GETPROCADDR(GetPhysicalDeviceSurfacePresentModesKHR);
    GETPROCADDR(GetPhysicalDeviceSurfacePresentModes2EXT);
    GETPROCADDR(GetPhysicalDeviceSurfaceCapabilitiesKHR);
    GETPROCADDR(GetPhysicalDeviceSurfaceCapabilities2KHR);
	GETPROCADDR(DestroySurfaceKHR);

	{
		scoped_lock l(global_lock);
		auto inst = getInstance(GetKey(instance));
		if (!inst)
			return nullptr;
			
		return inst->table.GetInstanceProcAddr(instance, pName);
	}
}
