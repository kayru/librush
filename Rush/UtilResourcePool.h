#pragma once

#include "UtilArray.h"
#include "UtilLog.h"
#include "UtilResourceHandle.h"

#include <limits>
#include <mutex>

namespace Rush
{
template <typename T, typename HANDLE_TYPE> class ResourcePool
{
public:
	typedef HANDLE_TYPE HandleType;
	typedef UntypedResourceHandle::IndexType IndexType;

	RUSH_DISALLOW_COPY_AND_ASSIGN(ResourcePool)

	ResourcePool()
	{
		push(T {});
	}

	~ResourcePool() { reset(); }

	template<typename DeducedT>
	HANDLE_TYPE push(DeducedT&& val) noexcept
	{
		std::lock_guard lock(m_mutex);

		u32 idx;
		if (m_empty.empty())
		{
			idx = m_size++;
			if (idx >= std::numeric_limits<IndexType>::max())
			{
				RUSH_LOG_FATAL("Resource pool is full");
			}

			if (idx % ChunkSize == 0)
			{
				m_chunks[idx / ChunkSize] = new T[ChunkSize];
			}
		}
		else
		{
			idx = m_empty.back();
			m_empty.pop_back();
		}

		const HANDLE_TYPE result = HANDLE_TYPE(UntypedResourceHandle(IndexType(idx)));
		(*this)[result] = std::forward<T>(val);
		return result;
	}

	void remove(HANDLE_TYPE h)
	{
		if (h.valid())
		{
			std::lock_guard lock(m_mutex);
			IndexType& slot = m_recent[m_removed % ReuseDelay];
			if (m_removed >= ReuseDelay)
			{
				m_empty.push_back(slot);
			}
			slot = h.index();
			++m_removed;
		}
	}

	void reset()
	{
		for (T*& chunk : m_chunks)
		{
			delete[] chunk;
			chunk = nullptr;
		}

		m_size = 0;
		m_removed = 0;
		m_empty.clear();
	}

	const T& operator[](HANDLE_TYPE h) const { return m_chunks[h.index() / ChunkSize][h.index() % ChunkSize]; }
	T& operator[](HANDLE_TYPE h) { return m_chunks[h.index() / ChunkSize][h.index() % ChunkSize]; }

private:
	static constexpr u32 ChunkSize = 64;
	static constexpr u32 ReuseDelay = 1024; // a stale handle must not alias the next resource created

	T*                      m_chunks[(std::numeric_limits<IndexType>::max() + 1) / ChunkSize] = {};
	std::mutex              m_mutex;
	u32                     m_size = 0;
	u64                     m_removed = 0;
	IndexType               m_recent[ReuseDelay] = {};
	DynamicArray<IndexType> m_empty;
};
}
