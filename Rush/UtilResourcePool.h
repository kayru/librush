#pragma once

#include "Rush.h"

#include "UtilLog.h"

#include <atomic>
#include <limits>
#include <new>
#include <type_traits>

namespace Rush
{
struct InvalidResourceHandle
{
};

struct UntypedResourceHandle
{
	typedef u16 IndexType;
	UntypedResourceHandle(IndexType _index) : m_index(_index) {}

	bool      valid() const { return m_index != 0; }
	IndexType index() const { return m_index; }

	IndexType m_index;
};

template <typename T> class ResourceHandle
{
public:
	typedef u16 IndexType;

	ResourceHandle() : m_index(0) {}
	ResourceHandle(InvalidResourceHandle) : m_index(0) {}
	explicit ResourceHandle(UntypedResourceHandle h) : m_index(h.index()) {}

	bool      valid() const { return m_index != 0; }
	IndexType index() const { return m_index; }

	bool operator==(const ResourceHandle<T>& rhs) const { return m_index == rhs.m_index; }
	bool operator!=(const ResourceHandle<T>& rhs) const { return m_index != rhs.m_index; }

	operator UntypedResourceHandle() const { return UntypedResourceHandle(m_index); }

private:
	ResourceHandle(IndexType idx) : m_index(idx) {}
	IndexType m_index;
};

template <typename T, typename HANDLE_TYPE> class ResourcePool
{
public:
	typedef HANDLE_TYPE HandleType;

	ResourcePool() { init(); }
	~ResourcePool() { destroyAll(); }

	ResourcePool(const ResourcePool&)            = delete;
	ResourcePool& operator=(const ResourcePool&) = delete;

	HANDLE_TYPE push(T&& val)
	{
		const u32 idx = acquireIndex();
		if (idx == 0)
		{
			RUSH_LOG_ERROR("ResourcePool is full (%u objects)", Capacity - 1);
			return HANDLE_TYPE(UntypedResourceHandle(0));
		}

		Slot& slot = slotAt(idx);
		new (slot.storage) T(std::move(val));
		slot.next.store(LiveMarker, std::memory_order_relaxed);

		return HANDLE_TYPE(UntypedResourceHandle(IndexType(idx)));
	}

	void remove(HANDLE_TYPE h)
	{
		if (!h.valid())
		{
			return;
		}

		const u32 idx  = h.index();
		Slot&     slot = slotAt(idx);
		RUSH_ASSERT(slot.next.load(std::memory_order_relaxed) == LiveMarker);
		slot.object()->~T();

		u64 head = m_freeHead.load(std::memory_order_relaxed);
		do
		{
			slot.next.store(u32(head), std::memory_order_relaxed);
		} while (!m_freeHead.compare_exchange_weak(
		    head, packHead(idx, headTag(head) + 1), std::memory_order_acq_rel, std::memory_order_relaxed));
	}

	void clear()
	{
		destroyAll();
		init();
	}

	const T& operator[](HANDLE_TYPE h) const { return *liveSlot(h.index()).object(); }
	T&       operator[](HANDLE_TYPE h) { return *liveSlot(h.index()).object(); }

private:
	typedef typename HANDLE_TYPE::IndexType IndexType;

	static constexpr u32 PageBits   = 8;
	static constexpr u32 PageSize   = 1u << PageBits;
	static constexpr u32 Capacity   = std::numeric_limits<IndexType>::max();
	static constexpr u32 PageCount  = (Capacity + PageSize - 1) / PageSize;
	static constexpr u32 LiveMarker = ~0u;

	static_assert(std::is_same_v<IndexType, UntypedResourceHandle::IndexType>);
	static_assert(std::atomic<u64>::is_always_lock_free);
	static_assert(std::atomic<u32>::is_always_lock_free);

	struct Slot
	{
		alignas(T) unsigned char storage[sizeof(T)];

		std::atomic<u32> next;

		T* object() { return std::launder(reinterpret_cast<T*>(storage)); }
	};

	static u64 packHead(u32 idx, u32 tag) { return u64(idx) | (u64(tag) << 32); }
	static u32 headTag(u64 head) { return u32(head >> 32); }

	Slot& slotAt(u32 idx) const
	{
		Slot* page = m_pages[idx >> PageBits].load(std::memory_order_relaxed);
		return page[idx & (PageSize - 1)];
	}

	Slot& liveSlot(u32 idx) const
	{
		Slot& slot = slotAt(idx);
		RUSH_ASSERT(slot.next.load(std::memory_order_relaxed) == LiveMarker);
		return slot;
	}

	u32 acquireIndex()
	{
		u64 head = m_freeHead.load(std::memory_order_acquire);
		while (u32(head) != 0)
		{
			const u32 next = slotAt(u32(head)).next.load(std::memory_order_relaxed);
			if (m_freeHead.compare_exchange_weak(
			        head, packHead(next, headTag(head) + 1), std::memory_order_acq_rel, std::memory_order_acquire))
			{
				return u32(head);
			}
		}

		u32 used = m_used.load(std::memory_order_relaxed);
		do
		{
			if (used >= Capacity)
			{
				return 0;
			}
		} while (!m_used.compare_exchange_weak(used, used + 1, std::memory_order_relaxed));

		ensurePage(used >> PageBits);
		return used;
	}

	void ensurePage(u32 pageIndex)
	{
		Slot* page = m_pages[pageIndex].load(std::memory_order_acquire);
		if (page)
		{
			return;
		}

		Slot* fresh = new Slot[PageSize];
		if (!m_pages[pageIndex].compare_exchange_strong(
		        page, fresh, std::memory_order_acq_rel, std::memory_order_acquire))
		{
			delete[] fresh;
		}
	}

	void init()
	{
		m_used.store(1, std::memory_order_relaxed);
		m_freeHead.store(0, std::memory_order_relaxed);
		ensurePage(0);

		Slot& nullSlot = slotAt(0);
		new (nullSlot.storage) T {};
		nullSlot.next.store(LiveMarker, std::memory_order_relaxed);
	}

	void destroyAll()
	{
		const u32 used = m_used.load(std::memory_order_acquire);
		for (u32 idx = 0; idx < used; ++idx)
		{
			Slot& slot = slotAt(idx);
			if (slot.next.load(std::memory_order_relaxed) == LiveMarker)
			{
				slot.object()->~T();
			}
		}

		for (std::atomic<Slot*>& page : m_pages)
		{
			delete[] page.exchange(nullptr, std::memory_order_relaxed);
		}

		m_used.store(0, std::memory_order_relaxed);
		m_freeHead.store(0, std::memory_order_relaxed);
	}

	std::atomic<Slot*> m_pages[PageCount] = {};
	std::atomic<u64>   m_freeHead         = 0;
	std::atomic<u32>   m_used             = 0;
};
} // namespace Rush
