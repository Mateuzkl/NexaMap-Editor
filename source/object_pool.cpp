//////////////////////////////////////////////////////////////////////
// This file is part of Remere's Map Editor
//////////////////////////////////////////////////////////////////////
// Remere's Map Editor is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// Remere's Map Editor is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program. If not, see <http://www.gnu.org/licenses/>.
//////////////////////////////////////////////////////////////////////

#ifdef _WIN32
	#ifndef NOMINMAX
		#define NOMINMAX
	#endif
#endif

#include "main.h"

#include "object_pool.h"
#include "map_region.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <mutex>
#include <new>

namespace {
	// Each allocation has exactly one owner. Slabs keep independent free lists
	// so closing a map can return empty slabs even while other tabs are live.
	constexpr std::size_t kSlabBytes = 1024 * 1024;
	constexpr std::array<std::size_t, 18> kClassSizes {
		32, 48, 64, 80, 96, 112, 128, 160, 192, 224, 256,
		320, 384, 448, 512, 768, 1024, 1152
	};
	struct Slab;
	union alignas(std::max_align_t) AllocationHeader {
		Slab* owner;
		AllocationHeader* next;
	};
	static_assert(sizeof(Floor) + sizeof(AllocationHeader) <= kClassSizes.back());
	static_assert(16 % alignof(AllocationHeader) == 0);

	struct Bucket;
	struct Slab {
		explicit Slab(Bucket& parent) :
			bucket(parent) { }
		Bucket& bucket;
		Slab* previous = nullptr;
		Slab* next = nullptr;
		AllocationHeader* free = nullptr;
		size_t used = 0;
		size_t live = 0;
		alignas(std::max_align_t) std::byte data[kSlabBytes];
	};

	struct Bucket {
		// Loading, selection and deferred disposal may run on different
		// threads. Never place a pointer into a queue that outlives its slab.
		std::mutex mutex;
		Slab* available = nullptr;

		void prepend(Slab* slab) noexcept {
			slab->next = available;
			if (available) {
				available->previous = slab;
			}
			available = slab;
		}

		void unlink(Slab* slab) noexcept {
			if (slab->previous) {
				slab->previous->next = slab->next;
			} else {
				available = slab->next;
			}
			if (slab->next) {
				slab->next->previous = slab->previous;
			}
			slab->next = slab->previous = nullptr;
		}

		void* allocate(size_t blockSize) {
			std::scoped_lock lock(mutex);
			if (!available) {
				prepend(new Slab(*this));
			}
			Slab* slab = available;
			auto* header = slab->free;
			if (header) {
				slab->free = header->next;
			} else {
				header = ::new (slab->data + slab->used) AllocationHeader;
				slab->used += blockSize;
			}
			header->owner = slab;
			++slab->live;
			if (!slab->free && slab->used + blockSize > kSlabBytes) {
				unlink(slab);
			}
			return header + 1;
		}

		void release(Slab* slab, AllocationHeader* header) noexcept {
			std::unique_lock lock(mutex);
			assert(slab->live > 0);
			if (!slab->previous && slab != available) {
				prepend(slab); // previously full
			}
			header->next = slab->free;
			slab->free = header;
			if (--slab->live == 0 && (slab != available || slab->next)) {
				unlink(slab);
				lock.unlock();
				delete slab;
			}
			// Retain at most one empty slab per size to avoid churn when
			// decoding a run of transient objects of the same size.
		}
	};
}

void* rme::allocatePooledObject(std::size_t size) {
	if (size > kClassSizes.back() - sizeof(AllocationHeader)) {
		if (size > SIZE_MAX - sizeof(AllocationHeader)) {
			throw std::bad_alloc();
		}
		auto* header = ::new (::operator new(size + sizeof(AllocationHeader))) AllocationHeader;
		header->owner = nullptr;
		return header + 1;
	}
	// Buckets remain valid for global objects destroyed after the GUI.
	static auto* buckets = new std::array<Bucket, kClassSizes.size()>();
	const auto it = std::lower_bound(kClassSizes.begin(), kClassSizes.end(), size + sizeof(AllocationHeader));
	return (*buckets)[it - kClassSizes.begin()].allocate(*it);
}

void rme::deallocatePooledObject(void* ptr) noexcept {
	if (!ptr) {
		return;
	}
	auto* header = static_cast<AllocationHeader*>(ptr) - 1;
	if (Slab* slab = header->owner) {
		slab->bucket.release(slab, header);
	} else {
		::operator delete(header);
	}
}
