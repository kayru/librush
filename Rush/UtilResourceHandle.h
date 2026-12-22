#pragma once

#include "Rush.h"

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
}
