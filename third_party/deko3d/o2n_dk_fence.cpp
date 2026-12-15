// Ounce2NX: the GPU semaphore a deko3d fence waits for. A fence signalled on
// a queue (dkQueueSignalFence) has passed once the semaphore word at its CPU
// address reaches its value (Fence::internalPoll). The runtime's service
// thread reads both after it signals a game sync's fence, so the game thread
// that waits for that sync can look at the word itself instead of asking the
// service thread to wait (src/runtime/nvn.c sync_wait_here). Needs
// source/dk_fence.h (upstream's, unmodified).
#include "dk_fence.h"

using namespace dk::detail;

extern "C" bool o2n_dk_fence_semaphore(DkFence const* obj, uint32_t volatile** sem,
                                       uint32_t* value)
{
	Fence const* f = obj; // DkFence is dk::detail::Fence inside deko3d (__DK_INTERNAL__)
	if (f->m_type != Fence::Internal || !f->m_internal.m_semaphoreCpuAddr)
		return false;
	*sem = f->m_internal.m_semaphoreCpuAddr;
	*value = f->m_internal.m_semaphoreValue;
	return true;
}
