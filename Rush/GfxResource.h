#pragma once

#include "GfxCommon.h"

#include <atomic>

namespace Rush
{

struct GfxRefCount
{
	GfxRefCount() = default;
	explicit GfxRefCount(u32 refs) : m_refs(refs) {}
	GfxRefCount(const GfxRefCount& rhs) noexcept : m_refs(rhs.m_refs.load()) {}
	GfxRefCount& operator=(const GfxRefCount& rhs) noexcept
	{
		m_refs = rhs.m_refs.load();
		return *this;
	}

	void addReference() { m_refs.fetch_add(1, std::memory_order_relaxed); }
	u32  removeReference()
	{
		const u32 previous = m_refs.fetch_sub(1, std::memory_order_acq_rel);
		RUSH_ASSERT(previous != 0);
		return previous;
	}

	std::atomic<u32> m_refs = 0;
};

struct GfxResourceBase : GfxRefCount
{
	GfxResourceBase() = default;
	GfxResourceBase(GfxResourceBase&&) noexcept = default;
	GfxResourceBase& operator = (GfxResourceBase&&) = default;
	GfxResourceBase(const GfxResourceBase&) = delete;
	~GfxResourceBase() = default;

	u32 getId() const { return m_id; }

private:
	u32 m_id = Gfx_GenerateUniqueId();
};

}
