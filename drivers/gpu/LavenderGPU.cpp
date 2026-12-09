/*
 * LavenderGPU: the Adreno 512 for programs to use.
 *
 * lavender_gpu.c wakes the GPU and starts the command processor (the ladder up to step 12, boot-arg
 * lavgpu=30); when the ring is up it calls LavenderGPUStart() and this service appears. A program
 * opens it with IOServiceOpen() and speaks four requests (selectors of IOConnectCallStructMethod):
 *
 *   0 kLavInfo     -> struct lav_info: version, whether the GPU is ready, how many streams went in, last fence
 *   1 kLavBufNew   <- struct lav_buf_new {size}, -> {handle, address}: a buffer of physically contiguous memory,
 *                     zeroed, write-combined; address is what the GPU calls it (the GPU's translation of this
 *                     driver is the identity, so it is the physical address). The program maps it with
 *                     IOConnectMapMemory64(handle as the memory type).
 *   2 kLavBufFree  <- struct lav_buf_free {handle}
 *   3 kLavSubmit   <- an array of 32-bit PM4 words, -> struct lav_submit_out {fence, status}: the words go into the
 *                     ring followed by a cache flush and a fence write, and the call returns when the GPU has
 *                     reached the fence (it is synchronous: one stream at a time).
 *
 * Nothing here protects the system from a program that names addresses it does not own: this is the bring-up
 * interface (one trusted client, a root test tool or the Metal plug-in), not a security boundary.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <mach/vm_param.h>
#include <sys/systm.h>
#include "SweetSurface.h"

extern "C" {
int lavender_gpu_service_ready(void);
uint32_t lavender_gpu_service_submit(const uint32_t * dwords, uint32_t count, int * status);
void LavenderGPUStart(void);
void LavenderGPUSelfTest(void);
uint32_t lavender_gpu_service_submit_async(const uint32_t * dwords, uint32_t count, int * status);
int lavender_gpu_wait_fence(uint32_t seq, uint32_t timeout_ms);
void lavender_gpu_flush_phys(uint64_t pa, uint64_t len);
}
uint32_t sweet_surface_seed_value(SweetSurface * s);

enum {
	kLavInfo        = 0,
	kLavBufNew      = 1,
	kLavBufFree     = 2,
	kLavSubmit      = 3,
	kLavSubmitBuf   = 4,
	kLavMetal       = 5,
	/* msm DRM / sweetgl-compatible selectors (10..16) */
	kLavGemNew      = 10,
	kLavGemClose    = 11,
	kLavImportSurf  = 12,
	kLavGemSubmit   = 13,
	kLavWaitFence   = 14,
	kLavGetParam    = 15,
	kLavCpuPrep     = 16,
};

#define LAV_BUFFERS     1024
#define LAV_CHIP_ID     0x05010200u     /* Adreno 512 (a512) */
#define LAV_GMEM_SIZE   0x00080000u     /* 512 KiB GMEM */
#define LAV_GMEM_BASE   0x00100000ull
#define LAV_MAX_FREQ    585000000ull
#define CP_INDIRECT_BUF 0x3fu

struct lav_bo {
	IOMemoryDescriptor *    mem;
	IOMemoryMap *           map;
	SweetSurface *          surf;
	uint64_t                addr;
	uint64_t                size;
	uint32_t                seed;
	uint32_t                last_seq;
	uint32_t                poolAt;
	uint32_t                poolN;
	bool                    cached;
};
#define LAV_BUFFER_MAX  (16ull << 20)
#define LAV_SUBMIT_MAX  65536           /* bytes of PM4 words in one stream */

struct lav_info {
	uint32_t version, ready, submits, last_fence;
};
struct lav_buf_new {
	uint64_t size;
	uint32_t handle, pad;
	uint64_t address;
};
struct lav_buf_free {
	uint32_t handle, pad;
};
struct lav_submit_out {
	uint32_t fence, status;
};
struct lav_submit_buf {
	uint32_t handle, offset, dwords, pad;
};

static IOLock * gLavLock;
static uint32_t gLavSubmits, gLavLast;

/*
 * 0721 (upstream 0341-0346): early physically contiguous write-combined GPU
 * pool below 4 GiB. Once userland boots, low RAM fragments and 10 MiB FBO
 * allocations trigger 60 ms vm_page_find_contiguous() stalls and OOM. Reserving
 * 128 MiB at StartIOKitMatching() lets bufferNew() carve subranges via
 * IOSubMemoryDescriptor in microseconds.
 */
#define LAV_POOL_PAGE   ((uint64_t)PAGE_SIZE)
static IOBufferMemoryDescriptor * gPool;
static uint64_t gPoolPhys, gPoolSize;
static uint8_t * gPoolUsed;
static uint32_t gPoolPages;
static volatile uint32_t gPoolState;    /* 0 untried, 1 running, 2 done */

static void
lavPoolInit(void)
{
	/*
	 * 0730: Cap early contiguous GPU pool at 128 MiB on 3 GB lavender units
	 * so AppleCLCD flip buffers, SpringBoard, and modem/WCN3990 DMA pools
	 * keep 64 MiB of extra low-RAM headroom during GUI bring-up.
	 */
	static const uint64_t sizes[] = {
		192ull << 20, 160ull << 20, 128ull << 20, 96ull << 20,
		64ull << 20, 48ull << 20, 32ull << 20, 16ull << 20
	};

	for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]) && gPool == NULL; i++) {
		IOBufferMemoryDescriptor * m = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMapWriteCombineCache,
		    sizes[i], 0x00000000FFFFF000ULL);
		IOLog("LavenderGPU: pool of %llu MB: %s\n", sizes[i] >> 20,
		    m != NULL ? "got it" : "no contiguous memory");
		if (m != NULL) {
			uint32_t pages = (uint32_t)(sizes[i] / LAV_POOL_PAGE);
			uint8_t * used = (uint8_t *)IOMalloc(pages);
			if (used == NULL) {
				m->release();
				return;
			}
			bzero(used, pages);
			gPoolPages = pages;
			gPoolUsed = used;
			gPoolPhys = m->getPhysicalSegment(0, NULL, kIOMemoryMapperNone);
			gPoolSize = sizes[i];
			gPool = m;
			IOLog("LavenderGPU: pool ready: pa %llx size %llu MB (%u pages)\n",
			    gPoolPhys, gPoolSize >> 20, gPoolPages);
		}
	}
	if (gPool == NULL) {
		IOLog("LavenderGPU: no pool: falling back to per-buffer allocations\n");
	}
}

static int64_t
lavPoolTake(uint32_t npages)
{
	uint32_t run = 0;

	/*
	 * 0724: Dual-ended allocator. Large BOs (>= 1 MiB, i.e. 64 x 16 KiB
	 * pages) carve from the top down; small command/shader/atlas BOs carve
	 * from the bottom up so small allocations never fragment 10 MiB FBOs.
	 */
	if (npages >= 64u) {
		for (uint32_t i = gPoolPages; i > 0; i--) {
			run = gPoolUsed[i - 1] ? 0 : run + 1;
			if (run == npages) {
				uint32_t start = i - 1;
				memset(gPoolUsed + start, 1, npages);
				return (int64_t)start;
			}
		}
		return -1;
	}
	for (uint32_t i = 0; i < gPoolPages; i++) {
		run = gPoolUsed[i] ? 0 : run + 1;
		if (run == npages) {
			memset(gPoolUsed + (i + 1 - npages), 1, npages);
			return (int64_t)(i + 1 - npages);
		}
	}
	return -1;
}

static void
lavPoolThread(void * arg, wait_result_t wr)
{
	(void)arg;
	(void)wr;
	lavPoolInit();
	gPoolState = 2;
	thread_terminate(current_thread());
}

extern "C" void
LavenderGPUPoolEarly(void)
{
	uint32_t v = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("lavgpu", &v, sizeof(v)) || v == 0) {
		return;
	}
	if (gLavLock == NULL) {
		gLavLock = IOLockAlloc();
	}
	gPoolState = 1;
	if (kernel_thread_start(lavPoolThread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		gPoolState = 0;
	}
}

class LavenderGPU : public IOService
{
	OSDeclareDefaultStructors(LavenderGPU);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(LavenderGPU, IOService);

bool
LavenderGPU::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "LavenderGPUUserClient");
	setName("LavenderGPU");
	registerService();
	return true;
}

void
LavenderGPUStart(void)
{
	IOService * provider = IOService::getPlatform();
	LavenderGPU * gpu;

	if (gLavLock == NULL) {
		gLavLock = IOLockAlloc();
	}
	for (int w = 0; gPoolState == 1 && w < 600; w++) {
		IOSleep(100);
	}
	if (gPool == NULL && gPoolState != 1) {
		lavPoolInit();
	}
	gpu = OSTypeAlloc(LavenderGPU);
	if (gpu == NULL || provider == NULL || !gpu->init() || !gpu->attach(provider)) {
		OSSafeReleaseNULL(gpu);
		IOLog("LavenderGPU: cannot create the service\n");
		return;
	}
	if (!gpu->start(provider)) {
		gpu->detach(provider);
		IOLog("LavenderGPU: the service did not start\n");
	} else {
		IOLog("LavenderGPU: service started\n");
	}
	gpu->release();
}

/*
 * Metal finds its device through the IOKit service of class IOAcceleratorES (the empty one the framebuffer driver publishes):
 * it reads MetalPluginName and MetalPluginClassName from it and loads /System/Library/Extensions/<name>.bundle. The properties
 * are put there only when a client asks (and taken away again), so the rest of the system keeps drawing as it did.
 */
static IOReturn
lavMetalSet(uint32_t on)
{
	OSDictionary * match = IOService::serviceMatching("IOAcceleratorES");
	IOService * accel = match != NULL ? IOService::copyMatchingService(match) : NULL;

	if (match != NULL) {
		match->release();
	}
	if (accel == NULL) {
		IOLog("LavenderGPU: Metal: there is no IOAcceleratorES service\n");
		return kIOReturnNotFound;
	}
	if (on) {
		accel->setProperty("MetalPluginName", "LavenderMetal");
		accel->setProperty("MetalPluginClassName", "LavenderMetalDevice");
	} else {
		accel->removeProperty("MetalPluginName");
		accel->removeProperty("MetalPluginClassName");
	}
	IOLog("LavenderGPU: Metal: plug-in properties %s on IOAcceleratorES\n", on ? "set" : "removed");
	accel->release();
	return kIOReturnSuccess;
}

class LavenderGPUUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(LavenderGPUUserClient);

	task_t                          fTask;
	struct lav_bo *                 fBos;   /* heap-allocated LAV_BUFFERS slots (keeps class <= 16 KiB) */

	IOReturn bufferNew(struct lav_buf_new * request);
	IOReturn bufferFree(uint32_t handle);
	IOReturn gemNew(uint64_t size, uint64_t * outHandle, uint64_t * outIova, uint64_t * outMap);
	IOReturn importSurface(uint32_t surfaceId, uint64_t * outHandle, uint64_t * outIova, uint64_t * outSize);
	IOReturn gemSubmit(IOExternalMethodArguments * args, uint64_t * outSeq);
	IOReturn cpuPrep(uint32_t handle);
	IOReturn submit(IOExternalMethodArguments * args, struct lav_submit_out * out);
	IOReturn submitBuf(const struct lav_submit_buf * request, struct lav_submit_out * out);
	IOReturn run(uint32_t * words, size_t size, struct lav_submit_out * out);

public:
	bool selfTest(void);
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(LavenderGPUUserClient, IOUserClient);

bool
LavenderGPUUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	fBos = (struct lav_bo *)IOMalloc(LAV_BUFFERS * sizeof(struct lav_bo));
	if (fBos == NULL) {
		return false;
	}
	bzero(fBos, LAV_BUFFERS * sizeof(struct lav_bo));
	return true;
}

IOReturn
LavenderGPUUserClient::clientClose(void)
{
	uint32_t maxSeq = 0;

	IOLockLock(gLavLock);
	if (fBos != NULL) {
		for (uint32_t i = 0; i < LAV_BUFFERS; i++) {
			if (fBos[i].mem != NULL && (int32_t)(fBos[i].last_seq - maxSeq) > 0) {
				maxSeq = fBos[i].last_seq;
			}
		}
	}
	IOLockUnlock(gLavLock);
	if (maxSeq != 0) {
		(void)lavender_gpu_wait_fence(maxSeq, 5000);
	}
	IOLockLock(gLavLock);
	if (fBos != NULL) {
		for (uint32_t i = 0; i < LAV_BUFFERS; i++) {
			if (fBos[i].map != NULL) {
				fBos[i].map->release();
				fBos[i].map = NULL;
			}
			if (fBos[i].surf != NULL) {
				fBos[i].surf->release();
				fBos[i].surf = NULL;
			}
			if (fBos[i].mem != NULL) {
				fBos[i].mem->release();
				fBos[i].mem = NULL;
			}
			if (fBos[i].poolN != 0 && gPoolUsed != NULL) {
				bzero(gPoolUsed + fBos[i].poolAt, fBos[i].poolN);
				fBos[i].poolN = 0;
			}
		}
		IOFree(fBos, LAV_BUFFERS * sizeof(struct lav_bo));
		fBos = NULL;
	}
	IOLockUnlock(gLavLock);
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

IOReturn
LavenderGPUUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	IOReturn ret = kIOReturnBadArgument;

	IOLockLock(gLavLock);
	if (fBos != NULL && type >= 1 && type <= LAV_BUFFERS && fBos[type - 1].mem != NULL) {
		fBos[type - 1].mem->retain();
		*memory = fBos[type - 1].mem;
		*options = fBos[type - 1].poolN != 0 ? kIOMapWriteCombineCache : 0;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gLavLock);
	return ret;
}

IOReturn
LavenderGPUUserClient::bufferNew(struct lav_buf_new * request)
{
	IOMemoryDescriptor * memory = NULL;
	uint64_t size = round_page_64(request->size);
	uint32_t slot = LAV_BUFFERS;
	uint32_t at = 0, npages = 0;

	if (request->size == 0 || size > LAV_BUFFER_MAX) {
		return kIOReturnBadArgument;
	}
	if (gPool != NULL) {
		int64_t first;

		npages = (uint32_t)(size / LAV_POOL_PAGE);
		IOLockLock(gLavLock);
		first = lavPoolTake(npages);
		IOLockUnlock(gLavLock);
		if (first >= 0) {
			at = (uint32_t)first;
			memory = IOSubMemoryDescriptor::withSubRange(gPool,
			    (uint64_t)at * LAV_POOL_PAGE, size, kIODirectionInOut);
			if (memory == NULL) {
				IOLockLock(gLavLock);
				bzero(gPoolUsed + at, npages);
				IOLockUnlock(gLavLock);
				npages = 0;
			} else {
				bzero((uint8_t *)gPool->getBytesNoCopy() + (uint64_t)at * LAV_POOL_PAGE, size);
				lavender_gpu_flush_phys(gPoolPhys + (uint64_t)at * LAV_POOL_PAGE, size);
			}
		} else {
			npages = 0;
		}
	}
	if (memory == NULL && (gPool == NULL || size < (256ull << 10))) {
		npages = 0;
		/*
		 * 0726: Only fall back to live contiguous allocation when no pool exists
		 * or for small (< 256 KiB) BOs. Large (>= 256 KiB) live contiguous allocs
		 * after boot never succeed and stall for ~100 ms scanning 158k pages.
		 */
		memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMapWriteCombineCache,
		    size, 0x00000000FFFFF000ULL);
	}
	if (memory == NULL) {
		IOLog("LavenderGPU: no contiguous memory for a buffer of %llu bytes\n", size);
		return kIOReturnNoMemory;
	}
	IOLockLock(gLavLock);
	if (fBos != NULL) {
		for (uint32_t i = 0; i < LAV_BUFFERS; i++) {
			if (fBos[i].mem == NULL) {
				slot = i;
				break;
			}
		}
	}
	if (slot == LAV_BUFFERS) {
		if (npages != 0 && gPoolUsed != NULL) {
			bzero(gPoolUsed + at, npages);
		}
		IOLockUnlock(gLavLock);
		memory->release();
		return kIOReturnNoResources;
	}
	fBos[slot].mem = memory;
	fBos[slot].map = NULL;
	fBos[slot].surf = NULL;
	fBos[slot].addr = npages != 0 ? gPoolPhys + (uint64_t)at * LAV_POOL_PAGE :
	    memory->getPhysicalSegment(0, NULL, kIOMemoryMapperNone);
	fBos[slot].size = size;
	fBos[slot].seed = 0;
	fBos[slot].last_seq = 0;
	fBos[slot].poolAt = at;
	fBos[slot].poolN = npages;
	fBos[slot].cached = false;
	request->handle = slot + 1;
	request->address = fBos[slot].addr;
	request->size = size;
	static uint32_t gLavBufLog;
	bool logBuf = gLavBufLog < 32;
	if (logBuf) {
		gLavBufLog++;
	}
	IOLockUnlock(gLavLock);
	if (logBuf) {
		IOLog("LavenderGPU: buffer %u: pa %llx size %llu\n", request->handle, request->address, size);
	}
	return kIOReturnSuccess;
}

IOReturn
LavenderGPUUserClient::bufferFree(uint32_t handle)
{
	IOReturn ret = kIOReturnBadArgument;
	IOMemoryMap * map = NULL;
	IOMemoryDescriptor * mem = NULL;
	SweetSurface * surf = NULL;
	uint32_t waitSeq = 0, poolAt = 0, poolN = 0;

	IOLockLock(gLavLock);
	if (fBos != NULL && handle >= 1 && handle <= LAV_BUFFERS && fBos[handle - 1].mem != NULL) {
		map = fBos[handle - 1].map;
		mem = fBos[handle - 1].mem;
		surf = fBos[handle - 1].surf;
		waitSeq = fBos[handle - 1].last_seq;
		poolAt = fBos[handle - 1].poolAt;
		poolN = fBos[handle - 1].poolN;
		fBos[handle - 1].map = NULL;
		fBos[handle - 1].mem = NULL;
		fBos[handle - 1].surf = NULL;
		fBos[handle - 1].addr = 0;
		fBos[handle - 1].size = 0;
		fBos[handle - 1].seed = 0;
		fBos[handle - 1].last_seq = 0;
		fBos[handle - 1].poolAt = 0;
		fBos[handle - 1].poolN = 0;
		fBos[handle - 1].cached = false;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gLavLock);
	if (waitSeq != 0) {
		(void)lavender_gpu_wait_fence(waitSeq, 5000);
	}
	if (map != NULL) {
		map->release();
	}
	if (surf != NULL) {
		surf->release();
	}
	if (mem != NULL) {
		mem->release();
	}
	/* Return pool pages only after the GPU fence has passed so reuse cannot race DMA. */
	if (poolN != 0 && gPoolUsed != NULL) {
		IOLockLock(gLavLock);
		bzero(gPoolUsed + poolAt, poolN);
		IOLockUnlock(gLavLock);
	}
	return ret;
}

/* The stream comes inline (up to 4 KB) or as a memory descriptor (larger); either way it is copied before use. */
IOReturn
LavenderGPUUserClient::submit(IOExternalMethodArguments * args, struct lav_submit_out * out)
{
	uint32_t * words;
	size_t size;

	if (args->structureInputDescriptor != NULL) {
		size = (size_t)args->structureInputDescriptor->getLength();
	} else {
		size = args->structureInputSize;
	}
	if (size == 0 || size > LAV_SUBMIT_MAX || (size & 3) != 0) {
		return kIOReturnBadArgument;
	}
	words = (uint32_t *)IOMalloc(size);
	if (words == NULL) {
		return kIOReturnNoMemory;
	}
	if (args->structureInputDescriptor != NULL) {
		if (args->structureInputDescriptor->readBytes(0, words, size) != size) {
			IOFree(words, size);
			return kIOReturnVMError;
		}
	} else {
		memcpy(words, args->structureInput, size);
	}
	return run(words, size, out);
}

IOReturn
LavenderGPUUserClient::run(uint32_t * words, size_t size, struct lav_submit_out * out)
{
	IOReturn ret = kIOReturnSuccess;
	int status = 0;

	IOLockLock(gLavLock);
	out->fence = lavender_gpu_service_submit(words, (uint32_t)(size / 4), &status);
	if (out->fence != 0) {
		gLavSubmits++;
		gLavLast = out->fence;
	}
	uint32_t submits = gLavSubmits;
	IOLockUnlock(gLavLock);
	if (submits <= 32 || status != 0) {
		IOLog("LavenderGPU: submit of %llu bytes: fence %u status %d, first words %08x %08x %08x %08x\n", (unsigned long long)size, out->fence, status, size >= 4 ? words[0] : 0, size >= 8 ? words[1] : 0, size >= 12 ? words[2] : 0, size >= 16 ? words[3] : 0);
	}
	out->status = (uint32_t)status;
	if (status != 0) {
		ret = kIOReturnIOError;
	}
	IOFree(words, size);
	return ret;
}

/* The stream is already in one of the client's buffers: copy it out of there, which avoids IOKit's large-input path. */
IOReturn
LavenderGPUUserClient::submitBuf(const struct lav_submit_buf * request, struct lav_submit_out * out)
{
	uint32_t * words;
	size_t size = (size_t)request->dwords * 4;
	IOReturn ret = kIOReturnBadArgument;

	if (request->dwords == 0 || size > LAV_SUBMIT_MAX || (request->offset & 3) != 0) {
		return kIOReturnBadArgument;
	}
	words = (uint32_t *)IOMalloc(size);
	if (words == NULL) {
		return kIOReturnNoMemory;
	}
	IOLockLock(gLavLock);
	if (fBos != NULL && request->handle >= 1 && request->handle <= LAV_BUFFERS && fBos[request->handle - 1].mem != NULL &&
	    (uint64_t)request->offset + size <= fBos[request->handle - 1].mem->getLength()) {
		if (fBos[request->handle - 1].mem->readBytes(request->offset, words, size) == size) {
			ret = kIOReturnSuccess;
		} else {
			ret = kIOReturnVMError;
		}
	}
	IOLockUnlock(gLavLock);
	if (ret != kIOReturnSuccess) {
		IOFree(words, size);
		return ret;
	}
	return run(words, size, out);
}

static uint32_t lav_pkt7(uint32_t opcode, uint32_t count);

IOReturn
LavenderGPUUserClient::gemNew(uint64_t size, uint64_t * outHandle, uint64_t * outIova, uint64_t * outMap)
{
	struct lav_buf_new bn;
	IOReturn ret;

	bzero(&bn, sizeof(bn));
	bn.size = size;
	ret = bufferNew(&bn);
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	IOMemoryDescriptor * mem = NULL;
	IOLockLock(gLavLock);
	if (fBos != NULL && bn.handle >= 1 && bn.handle <= LAV_BUFFERS && fBos[bn.handle - 1].mem != NULL) {
		mem = fBos[bn.handle - 1].mem;
		mem->retain();
	}
	IOLockUnlock(gLavLock);
	if (mem == NULL) {
		return kIOReturnAborted;
	}
	IOMemoryMap * map = mem->createMappingInTask(fTask, 0,
	    kIOMapAnywhere | kIOMapWriteCombineCache);
	if (map == NULL) {
		mem->release();
		bufferFree(bn.handle);
		return kIOReturnVMError;
	}
	uint64_t mapAddr = (uint64_t)map->getAddress();
	bool attached = false;
	IOLockLock(gLavLock);
	if (fBos != NULL && bn.handle >= 1 && bn.handle <= LAV_BUFFERS && fBos[bn.handle - 1].mem == mem) {
		fBos[bn.handle - 1].map = map;
		attached = true;
	}
	IOLockUnlock(gLavLock);
	mem->release();
	if (!attached) {
		map->release();
		return kIOReturnAborted;
	}
	*outHandle = bn.handle;
	*outIova = bn.address;
	*outMap = mapAddr;
	return kIOReturnSuccess;
}

IOReturn
LavenderGPUUserClient::importSurface(uint32_t surfaceId, uint64_t * outHandle, uint64_t * outIova, uint64_t * outSize)
{
	SweetSurface * surf = sweet_surface_copy(surfaceId);
	if (surf == NULL || surf->memory == NULL) {
		if (surf != NULL) {
			surf->release();
		}
		return kIOReturnNotFound;
	}
	/*
	 * 0718: only share single-plane 32-bpp surfaces with 64-byte aligned rows
	 * directly with the GPU; text masks (e.g. LA08) and unaligned rows fall
	 * back cleanly to eagl.c copy_surface().
	 */
	if (surf->bytesPerElement != 4 || surf->planeCount > 1 || (surf->bytesPerRow & 63) != 0) {
		surf->release();
		return kIOReturnUnsupported;
	}
	IOByteCount segLen = 0;
	uint64_t pa = surf->memory->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	uint64_t sz = surf->allocSize ? (uint64_t)surf->allocSize : (uint64_t)surf->memory->getLength();
	if (pa == 0 || sz == 0 || pa >= 0x100000000ULL || (uint64_t)segLen < sz) {
		surf->release();
		return kIOReturnUnsupported;
	}
	uint32_t slot = LAV_BUFFERS;
	IOLockLock(gLavLock);
	if (fBos != NULL) {
		for (uint32_t i = 0; i < LAV_BUFFERS; i++) {
			if (fBos[i].mem == NULL) {
				slot = i;
				break;
			}
		}
	}
	if (slot == LAV_BUFFERS) {
		IOLockUnlock(gLavLock);
		surf->release();
		return kIOReturnNoResources;
	}
	uint32_t initSeed = sweet_surface_seed_value(surf);
	surf->memory->retain();
	fBos[slot].mem = surf->memory;
	fBos[slot].map = NULL;
	fBos[slot].surf = surf;        /* transfers sweet_surface_copy() ref */
	fBos[slot].addr = pa;
	fBos[slot].size = sz;
	fBos[slot].seed = initSeed;
	fBos[slot].last_seq = 0;
	fBos[slot].poolAt = 0;
	fBos[slot].poolN = 0;
	fBos[slot].cached = true;
	IOLockUnlock(gLavLock);
	lavender_gpu_flush_phys(pa, sz);
	*outHandle = slot + 1;
	*outIova = pa;
	*outSize = sz;
	return kIOReturnSuccess;
}

IOReturn
LavenderGPUUserClient::cpuPrep(uint32_t handle)
{
	uint64_t pa = 0;
	uint64_t sz = 0;
	uint32_t waitSeq = 0;
	bool cached = false;

	IOLockLock(gLavLock);
	if (fBos != NULL && handle >= 1 && handle <= LAV_BUFFERS && fBos[handle - 1].mem != NULL) {
		pa = fBos[handle - 1].addr;
		sz = fBos[handle - 1].size;
		waitSeq = fBos[handle - 1].last_seq;
		cached = fBos[handle - 1].cached;
	}
	IOLockUnlock(gLavLock);
	if (pa == 0 || sz == 0) {
		return kIOReturnBadArgument;
	}
	/*
	 * 0724: Wait for any in-flight async GPU submit touching this BO before
	 * Mesa writes or reads it on the CPU (prevents active IB/texture races).
	 */
	if (waitSeq != 0) {
		(void)lavender_gpu_wait_fence(waitSeq, 5000);
	}
	if (cached) {
		lavender_gpu_flush_phys(pa, sz);
	}
	return kIOReturnSuccess;
}

IOReturn
LavenderGPUUserClient::gemSubmit(IOExternalMethodArguments * args, uint64_t * outSeq)
{
	const uint8_t * buf = NULL;
	uint8_t * ownedBuf = NULL;
	size_t size = 0;

	if (args->structureInputDescriptor != NULL) {
		size = (size_t)args->structureInputDescriptor->getLength();
		if (size < 8 || size > LAV_SUBMIT_MAX) {
			return kIOReturnBadArgument;
		}
		ownedBuf = (uint8_t *)IOMalloc(size);
		if (ownedBuf == NULL) {
			return kIOReturnNoMemory;
		}
		if (args->structureInputDescriptor->readBytes(0, ownedBuf, size) != size) {
			IOFree(ownedBuf, size);
			return kIOReturnVMError;
		}
		buf = ownedBuf;
	} else {
		buf = (const uint8_t *)args->structureInput;
		size = args->structureInputSize;
	}
	if (buf == NULL || size < 8) {
		if (ownedBuf != NULL) {
			IOFree(ownedBuf, size);
		}
		return kIOReturnBadArgument;
	}
	uint32_t nib = ((const uint32_t *)buf)[0];
	uint32_t nbos = ((const uint32_t *)buf)[1];
	if (nib == 0 || nib > 256 || size < 8 + (size_t)nib * 16) {
		if (ownedBuf != NULL) {
			IOFree(ownedBuf, size);
		}
		return kIOReturnBadArgument;
	}
	const uint32_t * handles = NULL;
	uint32_t handleCount = 0;
	if (nbos > 0 && nbos <= LAV_BUFFERS && size >= 8 + (size_t)nib * 16 + (size_t)nbos * 4) {
		handles = (const uint32_t *)(buf + 8 + (size_t)nib * 16);
		handleCount = nbos;
		for (uint32_t i = 0; i < handleCount; i++) {
			uint32_t h = handles[i];
			uint64_t pa = 0;
			uint64_t sz = 0;
			bool needFlush = false;
			IOLockLock(gLavLock);
			if (fBos != NULL && h >= 1 && h <= LAV_BUFFERS && fBos[h - 1].mem != NULL && fBos[h - 1].cached) {
				/*
				 * 0720 (ios-b0s 0242): skip flushing imported SweetSurfaces unless
				 * their CPU write seed advanced (or they wrap client memory).
				 */
				SweetSurface * s = fBos[h - 1].surf;
				if (s != NULL && !s->wrapped) {
					uint32_t curSeed = sweet_surface_seed_value(s);
					if (curSeed != fBos[h - 1].seed || fBos[h - 1].last_seq == 0) {
						fBos[h - 1].seed = curSeed;
						needFlush = true;
					}
				} else {
					needFlush = true;
				}
				if (needFlush) {
					pa = fBos[h - 1].addr;
					sz = fBos[h - 1].size;
				}
			}
			IOLockUnlock(gLavLock);
			if (needFlush && pa != 0 && sz != 0) {
				lavender_gpu_flush_phys(pa, sz);
			}
		}
	}
	size_t pktBytes = (size_t)nib * 16;
	uint32_t * words = (uint32_t *)IOMalloc(pktBytes);
	if (words == NULL) {
		if (ownedBuf != NULL) {
			IOFree(ownedBuf, size);
		}
		return kIOReturnNoMemory;
	}
	const uint32_t * ib = (const uint32_t *)(buf + 8);
	for (uint32_t i = 0; i < nib; i++) {
		words[i * 4 + 0] = lav_pkt7(CP_INDIRECT_BUF, 3);
		words[i * 4 + 1] = ib[i * 4 + 0];
		words[i * 4 + 2] = ib[i * 4 + 1];
		words[i * 4 + 3] = ib[i * 4 + 2];
	}
	int status = 0;
	uint32_t seq = 0;
	IOLockLock(gLavLock);
	seq = lavender_gpu_service_submit_async(words, (uint32_t)(pktBytes / 4), &status);
	if (seq != 0 && status == 0) {
		gLavSubmits++;
		gLavLast = seq;
		if (fBos != NULL && handles != NULL) {
			for (uint32_t i = 0; i < handleCount; i++) {
				uint32_t h = handles[i];
				if (h >= 1 && h <= LAV_BUFFERS && fBos[h - 1].mem != NULL) {
					fBos[h - 1].last_seq = seq;
				}
			}
		}
	}
	IOLockUnlock(gLavLock);
	IOFree(words, pktBytes);
	if (ownedBuf != NULL) {
		IOFree(ownedBuf, size);
	}
	if (status != 0 || seq == 0) {
		return kIOReturnIOError;
	}
	*outSeq = seq;
	return kIOReturnSuccess;
}

IOReturn
LavenderGPUUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	union {
		struct lav_info info;
		struct lav_buf_new bufNew;
		struct lav_buf_free bufFree;
		struct lav_submit_out out;
	} r;
	size_t size = args->structureInputSize;
	IOReturn ret = kIOReturnSuccess;
	size_t outSize = 0;

	bzero(&r, sizeof(r));
	switch (selector) {
	case kLavInfo:
		r.info.version = 1;
		r.info.ready = lavender_gpu_service_ready() ? 1 : 0;
		r.info.submits = gLavSubmits;
		r.info.last_fence = gLavLast;
		outSize = sizeof(r.info);
		break;
	case kLavBufNew:
		if (args->structureInput == NULL || size < sizeof(uint64_t)) {
			return kIOReturnBadArgument;
		}
		memcpy(&r.bufNew, args->structureInput, size < sizeof(r.bufNew) ? size : sizeof(r.bufNew));
		ret = bufferNew(&r.bufNew);
		outSize = sizeof(r.bufNew);
		break;
	case kLavBufFree:
		if (args->structureInput == NULL || size < sizeof(uint32_t)) {
			return kIOReturnBadArgument;
		}
		memcpy(&r.bufFree, args->structureInput, size < sizeof(r.bufFree) ? size : sizeof(r.bufFree));
		ret = bufferFree(r.bufFree.handle);
		break;
	case kLavSubmit:
		if (!lavender_gpu_service_ready()) {
			return kIOReturnNotReady;
		}
		ret = submit(args, &r.out);
		outSize = sizeof(r.out);
		break;
	case kLavSubmitBuf:
		if (args->structureInput == NULL || size < sizeof(struct lav_submit_buf)) {
			return kIOReturnBadArgument;
		}
		if (!lavender_gpu_service_ready()) {
			return kIOReturnNotReady;
		}
		ret = submitBuf((const struct lav_submit_buf *)args->structureInput, &r.out);
		outSize = sizeof(r.out);
		break;
	case kLavMetal:
		if (args->structureInput == NULL || size < sizeof(uint32_t)) {
			return kIOReturnBadArgument;
		}
		ret = lavMetalSet(*(const uint32_t *)args->structureInput);
		break;
	case kLavGemNew:
		if (args->scalarInputCount < 1 || args->scalarOutputCount < 3) {
			return kIOReturnBadArgument;
		}
		ret = gemNew(args->scalarInput[0], &args->scalarOutput[0],
		    &args->scalarOutput[1], &args->scalarOutput[2]);
		args->scalarOutputCount = 3;
		break;
	case kLavGemClose:
		if (args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}
		ret = bufferFree((uint32_t)args->scalarInput[0]);
		break;
	case kLavImportSurf:
		if (args->scalarInputCount < 1 || args->scalarOutputCount < 3) {
			return kIOReturnBadArgument;
		}
		ret = importSurface((uint32_t)args->scalarInput[0], &args->scalarOutput[0],
		    &args->scalarOutput[1], &args->scalarOutput[2]);
		args->scalarOutputCount = 3;
		break;
	case kLavGemSubmit:
		if (!lavender_gpu_service_ready()) {
			return kIOReturnNotReady;
		}
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		ret = gemSubmit(args, &args->scalarOutput[0]);
		args->scalarOutputCount = 1;
		break;
	case kLavWaitFence: {
		uint32_t seq = args->scalarInputCount > 0 ? (uint32_t)args->scalarInput[0] : 0;
		uint32_t ms = args->scalarInputCount > 1 ? (uint32_t)args->scalarInput[1] : 5000;
		int werr = lavender_gpu_wait_fence(seq, ms);
		ret = werr == 0 ? kIOReturnSuccess : kIOReturnTimeout;
		break;
	}
	case kLavGetParam:
		if (args->scalarOutputCount < 5) {
			return kIOReturnBadArgument;
		}
		args->scalarOutput[0] = LAV_CHIP_ID;
		args->scalarOutput[1] = LAV_GMEM_SIZE;
		args->scalarOutput[2] = LAV_GMEM_BASE;
		args->scalarOutput[3] = LAV_MAX_FREQ;
		args->scalarOutput[4] = 0;
		args->scalarOutputCount = 5;
		break;
	case kLavCpuPrep:
		if (args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}
		ret = cpuPrep((uint32_t)args->scalarInput[0]);
		break;
	default:
		IOLog("LavenderGPU: request %u is not known here\n", selector);
		return kIOReturnUnsupported;
	}
	if (args->structureOutput != NULL && outSize != 0) {
		if (args->structureOutputSize > outSize) {
			args->structureOutputSize = (uint32_t)outSize;
		}
		memcpy(args->structureOutput, &r, args->structureOutputSize);
	}
	return ret;
}

/* PM4 type 7 header: odd parity of the count and of the opcode, as the CP wants it. */
static uint32_t
lav_parity(uint32_t v)
{
	v ^= v >> 16;
	v ^= v >> 8;
	v ^= v >> 4;
	return (0x9669u >> (v & 0xf)) & 1u;
}

static uint32_t
lav_pkt7(uint32_t opcode, uint32_t count)
{
	return 0x70000000u | (count & 0x3fff) | (lav_parity(count) << 15) | ((opcode & 0x7f) << 16) | (lav_parity(opcode) << 23);
}

/*
 * What a program would do, from inside the kernel: open (initWithTask), ask for the state, make a buffer, have the
 * GPU write two words into it with CP_MEM_WRITE through a submitted stream, read them back, give the buffer back.
 */
bool
LavenderGPUUserClient::selfTest(void)
{
	IOExternalMethodArguments args;
	struct lav_info info;
	struct lav_buf_new bn;
	struct lav_buf_free bf;
	struct lav_submit_out out;
	uint32_t stream[8];
	volatile uint32_t * words;
	IOReturn ret;
	bool ok = false;

	bzero(&args, sizeof(args));
	bzero(&info, sizeof(info));
	args.structureOutput = &info;
	args.structureOutputSize = sizeof(info);
	ret = externalMethod(kLavInfo, &args, NULL, NULL, NULL);
	IOLog("LavenderGPU: selftest info: ret %x version %u ready %u submits %u last %u\n", ret, info.version, info.ready, info.submits, info.last_fence);

	bzero(&bn, sizeof(bn));
	bn.size = 4096;
	bzero(&args, sizeof(args));
	args.structureInput = &bn;
	args.structureInputSize = sizeof(bn);
	args.structureOutput = &bn;
	args.structureOutputSize = sizeof(bn);
	ret = externalMethod(kLavBufNew, &args, NULL, NULL, NULL);
	IOLog("LavenderGPU: selftest buffer: ret %x handle %u address %llx size %llu\n", ret, bn.handle, bn.address, bn.size);
	if (ret != kIOReturnSuccess || bn.handle == 0) {
		return false;
	}
	words = fBos[bn.handle - 1].poolN != 0 ?
	    (volatile uint32_t *)((uint8_t *)gPool->getBytesNoCopy() + (uint64_t)fBos[bn.handle - 1].poolAt * LAV_POOL_PAGE) :
	    (volatile uint32_t *)((IOBufferMemoryDescriptor *)fBos[bn.handle - 1].mem)->getBytesNoCopy();

	stream[0] = lav_pkt7(61, 3);                    /* CP_MEM_WRITE: address, then the words */
	stream[1] = (uint32_t)bn.address;
	stream[2] = (uint32_t)(bn.address >> 32);
	stream[3] = 0x5eed1234u;
	stream[4] = lav_pkt7(61, 3);
	stream[5] = (uint32_t)(bn.address + 4);
	stream[6] = (uint32_t)((bn.address + 4) >> 32);
	stream[7] = 0x600dcafeu;
	bzero(&args, sizeof(args));
	bzero(&out, sizeof(out));
	args.structureInput = stream;
	args.structureInputSize = sizeof(stream);
	args.structureOutput = &out;
	args.structureOutputSize = sizeof(out);
	ret = externalMethod(kLavSubmit, &args, NULL, NULL, NULL);
	IOLog("LavenderGPU: selftest submit: ret %x fence %u status %u, buffer words %08x %08x (want 5eed1234 600dcafe)\n",
	    ret, out.fence, out.status, words[0], words[1]);
	ok = ret == kIOReturnSuccess && words[0] == 0x5eed1234u && words[1] == 0x600dcafeu;

	bzero(&bf, sizeof(bf));
	bf.handle = bn.handle;
	bzero(&args, sizeof(args));
	args.structureInput = &bf;
	args.structureInputSize = sizeof(bf);
	ret = externalMethod(kLavBufFree, &args, NULL, NULL, NULL);
	IOLog("LavenderGPU: selftest free: ret %x; %s\n", ret, ok ? "PASSED" : "FAILED");
	return ok;
}

void
LavenderGPUSelfTest(void)
{
	LavenderGPUUserClient * client = OSTypeAlloc(LavenderGPUUserClient);

	if (client == NULL || !client->init() || !client->initWithTask(kernel_task, NULL, 0, NULL)) {
		IOLog("LavenderGPU: selftest: no client\n");
		OSSafeReleaseNULL(client);
		return;
	}
	client->selfTest();
	client->clientClose();
	client->release();
}

extern "C" void *
lavender_alloc_wcomb_pool(uint32_t size, uint64_t * pa_out)
{
	IOBufferMemoryDescriptor * m = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMapWriteCombineCache,
	    size, 0x00000000FFFFF000ULL);
	if (m == NULL) {
		return NULL;
	}
	uint64_t pa = m->getPhysicalSegment(0, NULL, kIOMemoryMapperNone);
	if (pa == 0 || pa + size > 0x100000000ULL) {
		m->release();
		return NULL;
	}
	IOMemoryMap * map = m->createMappingInTask(kernel_task, 0,
	    kIOMapAnywhere | kIOMapWriteCombineCache);
	if (map == NULL) {
		m->release();
		return NULL;
	}
	void * va = (void *)map->getAddress();
	if (va == NULL) {
		map->release();
		m->release();
		return NULL;
	}
	bzero(va, size);
	if (pa_out != NULL) {
		*pa_out = pa;
	}
	/* Permanently retained DMA pool (lives for system uptime). */
	return va;
}
