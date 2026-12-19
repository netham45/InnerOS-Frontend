/* LD_PRELOAD shim for renderer-lost.c: the first RLOST_DEVICES (default 1) VkDevices the process creates answer VK_ERROR_DEVICE_LOST from their RLOST_AFTER-th (default 40) queue
 * submission on, and so do the waits that go with it (vkQueueWaitIdle, vkDeviceWaitIdle, vkWaitSemaphores): a device that is lost for good, as the compositor's is after a GPU reset.
 * Devices created later are untouched. Counts go to stderr at exit.
 *
 * wlroots calls vkCreateDevice, vkGetDeviceQueue, vkQueueSubmit, vkQueueWaitIdle and vkDeviceWaitIdle by symbol and the rest (vkQueueSubmit2KHR, vkWaitSemaphoresKHR) through
 * vkGetDeviceProcAddr: both are interposed. Host stand-in only. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define MAX_DEVICES 16
#define MAX_QUEUES 64
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static VkDevice devices[MAX_DEVICES];
static VkQueue queues[MAX_QUEUES];
static unsigned queue_device[MAX_QUEUES];   /* 1-based ordinal of the queue's device */
static unsigned device_count, queue_count;
static atomic_uint submits[MAX_DEVICES + 1], refused[MAX_DEVICES + 1];
static unsigned lose_after = 40, lose_devices = 1;

static void *real(const char *name) {
	void *f = dlsym(RTLD_NEXT, name);
	if (!f) { fprintf(stderr, "renderer-lost-vk: no %s\n", name); abort(); }
	return f;
}
static unsigned device_ordinal(VkDevice device) {
	unsigned ordinal = 0;
	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < device_count; i++)
		if (devices[i] == device) ordinal = i + 1;
	pthread_mutex_unlock(&lock);
	return ordinal;
}
static unsigned queue_ordinal(VkQueue queue) {
	unsigned ordinal = 0;
	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < queue_count; i++)
		if (queues[i] == queue) ordinal = queue_device[i];
	pthread_mutex_unlock(&lock);
	return ordinal;
}
static int is_lost(unsigned ordinal) {
	return ordinal >= 1 && ordinal <= lose_devices && atomic_load(&submits[ordinal]) >= lose_after;
}
/* a submission: counted while the device is alive, refused (counted separately) once it is lost */
static int refuse(unsigned ordinal, uint32_t count) {
	if (!count || ordinal < 1) return 0;
	if (is_lost(ordinal)) {
		if (atomic_fetch_add(&refused[ordinal], 1) == 0)
			fprintf(stderr, "renderer-lost-vk: device %u lost (after %u submissions): VK_ERROR_DEVICE_LOST\n", ordinal, atomic_load(&submits[ordinal]));
		return 1;
	}
	atomic_fetch_add(&submits[ordinal], 1);
	return 0;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo *info, const VkAllocationCallbacks *alloc, VkDevice *device) {
	VkResult (*f)(VkPhysicalDevice, const VkDeviceCreateInfo *, const VkAllocationCallbacks *, VkDevice *) = real("vkCreateDevice");
	VkResult result = f(physical, info, alloc, device);
	if (result == VK_SUCCESS) {
		pthread_mutex_lock(&lock);
		if (device_count < MAX_DEVICES) devices[device_count++] = *device;
		fprintf(stderr, "renderer-lost-vk: device %u created\n", device_count);
		pthread_mutex_unlock(&lock);
	}
	return result;
}
VKAPI_ATTR void VKAPI_CALL vkGetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue *queue) {
	void (*f)(VkDevice, uint32_t, uint32_t, VkQueue *) = real("vkGetDeviceQueue");
	f(device, family, index, queue);
	const unsigned ordinal = device_ordinal(device);
	pthread_mutex_lock(&lock);
	if (queue_count < MAX_QUEUES) { queues[queue_count] = *queue; queue_device[queue_count++] = ordinal; }
	pthread_mutex_unlock(&lock);
}
VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *info, VkFence fence) {
	VkResult (*f)(VkQueue, uint32_t, const VkSubmitInfo *, VkFence) = real("vkQueueSubmit");
	return refuse(queue_ordinal(queue), count) ? VK_ERROR_DEVICE_LOST : f(queue, count, info, fence);
}
VKAPI_ATTR VkResult VKAPI_CALL vkQueueWaitIdle(VkQueue queue) {
	VkResult (*f)(VkQueue) = real("vkQueueWaitIdle");
	return is_lost(queue_ordinal(queue)) ? VK_ERROR_DEVICE_LOST : f(queue);
}
VKAPI_ATTR VkResult VKAPI_CALL vkDeviceWaitIdle(VkDevice device) {
	VkResult (*f)(VkDevice) = real("vkDeviceWaitIdle");
	return is_lost(device_ordinal(device)) ? VK_ERROR_DEVICE_LOST : f(device);
}

static PFN_vkQueueSubmit2 real_submit2;
static PFN_vkWaitSemaphores real_wait;
static VKAPI_ATTR VkResult VKAPI_CALL my_submit2(VkQueue queue, uint32_t count, const VkSubmitInfo2 *info, VkFence fence) {
	return refuse(queue_ordinal(queue), count) ? VK_ERROR_DEVICE_LOST : real_submit2(queue, count, info, fence);
}
static VKAPI_ATTR VkResult VKAPI_CALL my_wait(VkDevice device, const VkSemaphoreWaitInfo *info, uint64_t timeout) {
	return is_lost(device_ordinal(device)) ? VK_ERROR_DEVICE_LOST : real_wait(device, info, timeout);
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char *name) {
	PFN_vkVoidFunction (*f)(VkDevice, const char *) = real("vkGetDeviceProcAddr");
	PFN_vkVoidFunction proc = f(device, name);
	if (!proc) return proc;
	if (!strcmp(name, "vkQueueSubmit2") || !strcmp(name, "vkQueueSubmit2KHR")) { real_submit2 = (PFN_vkQueueSubmit2)proc; return (PFN_vkVoidFunction)my_submit2; }
	if (!strcmp(name, "vkWaitSemaphores") || !strcmp(name, "vkWaitSemaphoresKHR")) { real_wait = (PFN_vkWaitSemaphores)proc; return (PFN_vkVoidFunction)my_wait; }
	if (!strcmp(name, "vkQueueSubmit")) return (PFN_vkVoidFunction)vkQueueSubmit;
	if (!strcmp(name, "vkQueueWaitIdle")) return (PFN_vkVoidFunction)vkQueueWaitIdle;
	if (!strcmp(name, "vkDeviceWaitIdle")) return (PFN_vkVoidFunction)vkDeviceWaitIdle;
	return proc;
}
__attribute__((constructor)) static void ctor(void) {
	const char *e = getenv("RLOST_AFTER");
	if (e) lose_after = (unsigned)atoi(e);
	e = getenv("RLOST_DEVICES");
	if (e) lose_devices = (unsigned)atoi(e);
}
__attribute__((destructor)) static void dtor(void) {
	for (unsigned i = 1; i <= device_count && i <= MAX_DEVICES; i++)
		fprintf(stderr, "renderer-lost-vk: device %u submits ok=%u refused=%u\n", i, atomic_load(&submits[i]), atomic_load(&refused[i]));
}
