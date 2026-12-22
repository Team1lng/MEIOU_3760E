#include "ring_buffer.h"
#include "ak_mem.h"
#include <string.h>
#include <time.h>

static char *ring_advance(const ring_buffer *ring, char *position, int count)
{
	int to_end = ring->tail - position;
	return count < to_end ? position + count : ring->head + (count - to_end);
}

/* The owner initializes before publishing the ring and releases after all
 * readers and writers have stopped. A live reset only moves the cursors. */
bool ring_buffer_init(ring_buffer *ring, int size, ak_mutex_t *mutex)
{
	if (!ring || !mutex || size <= 0)
		return false;
	if (ring->head && ring->mutex == mutex && size == ring->ring_len)
		return ring_buffer_reset(ring, NULL);
	char *storage = ak_mem_alloc(MODULE_ID_MEMORY, size);
	if (!storage)
		return false;
	if (ring->head) {
		ak_mem_free(ring->head);
	} else if (ak_thread_cond_init(&ring->cond) != 0) {
		ak_mem_free(storage);
		return false;
	}
	ring->mutex = mutex;
	ring->head = storage;
	ring->tail = storage + size;
	ring->w_addr = ring->r_addr = storage;
	ring->ring_len = size;
	ring->cache_len = 0;
	return true;
}

bool ring_buffer_reset(ring_buffer *ring, unsigned int *generation)
{
	if (!ring || !ring->mutex)
		return false;
	ak_thread_mutex_lock(ring->mutex);
	ring->w_addr = ring->r_addr = ring->head;
	ring->cache_len = 0;
	if (generation)
		++*generation;
	ak_thread_mutex_unlock(ring->mutex);
	return true;
}

bool ring_buffer_write(ring_buffer *ring, char *data, int size)
{
	if (!ring || !ring->mutex || !data || size <= 0 || size > ring->ring_len)
		return false;
	ak_thread_mutex_lock(ring->mutex);
	int first = ring->tail - ring->w_addr;
	if (first > size)
		first = size;
	memcpy(ring->w_addr, data, first);
	if (size > first)
		memcpy(ring->head, data + first, size - first);
	ring->w_addr = ring_advance(ring, ring->w_addr, size);

	int free_bytes = ring->ring_len - ring->cache_len;
	if (size > free_bytes) {
		ring->r_addr = ring_advance(ring, ring->r_addr, size - free_bytes);
		ring->cache_len = ring->ring_len;
	} else {
		ring->cache_len += size;
	}
	ak_thread_cond_broadcast(&ring->cond);
	ak_thread_mutex_unlock(ring->mutex);
	return true;
}

void ring_buffer_wake(ring_buffer *ring)
{
	if (!ring || !ring->mutex)
		return;
	ak_thread_mutex_lock(ring->mutex);
	ak_thread_cond_broadcast(&ring->cond);
	ak_thread_mutex_unlock(ring->mutex);
}

int ring_buffer_read(ring_buffer *ring, char *data, int size)
{
	return ring_buffer_read_generation(ring, data, size, NULL, NULL);
}

int ring_buffer_read_generation(ring_buffer *ring, char *data, int size,
		const unsigned int *generation, unsigned int *read_generation)
{
	if (!ring || !ring->mutex || !data || size <= 0)
		return -1;
	ak_thread_mutex_lock(ring->mutex);
	if (!ring->cache_len) {
		struct timespec deadline;
		clock_gettime(CLOCK_REALTIME, &deadline);
		deadline.tv_nsec += 10 * 1000 * 1000;
		if (deadline.tv_nsec >= 1000000000) {
			deadline.tv_sec++;
			deadline.tv_nsec -= 1000000000;
		}
		ak_thread_cond_timedwait(&ring->cond, ring->mutex, &deadline);
	}
	if (size > ring->cache_len)
		size = ring->cache_len;
	int first = ring->tail - ring->r_addr;
	if (first > size)
		first = size;
	memcpy(data, ring->r_addr, first);
	if (size > first)
		memcpy(data + first, ring->head, size - first);
	ring->r_addr = ring_advance(ring, ring->r_addr, size);
	ring->cache_len -= size;
	if (generation && read_generation)
		*read_generation = *generation;
	ak_thread_mutex_unlock(ring->mutex);
	return size;
}

bool ring_buffer_release(ring_buffer *ring)
{
	if (!ring || !ring->head)
		return false;
	ak_thread_cond_destroy(&ring->cond);
	ak_mem_free(ring->head);
	ring->head = ring->tail = ring->r_addr = ring->w_addr = NULL;
	ring->cache_len = ring->ring_len = 0;
	ring->mutex = NULL;
	return true;
}
