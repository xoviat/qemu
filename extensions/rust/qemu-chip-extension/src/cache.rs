// SPDX-License-Identifier: GPL-2.0-or-later
//! Reusable functional write-back, write-allocate data cache model.
//!
//! The model is intentionally simple: it has configurable power-of-two line
//! size and line count, direct-mapped entries, region-relative indexing and
//! backing memory owned by each configured region.  It is not cycle accurate
//! and does not claim a particular Cortex-M cache geometry.

use crate::ffi::{CacheOp, MemoryAccess};
use crate::{ExtensionError, Result};

const MAX_ACCESS_SIZE: usize = 8;

/// Extension-provided coherence controller behavior.
///
/// Offsets and sizes passed to [`read`](Self::read) and
/// [`write`](Self::write) match the C ABI: offsets are relative to the
/// cacheable region, sizes are 1, 2, 4 or 8 bytes and values are
/// little-endian.
pub trait CacheController: 'static {
    fn read(&mut self, region: u32, offset: u64, size: u32, access: MemoryAccess) -> u64;

    fn write(&mut self, region: u32, offset: u64, value: u64, size: u32, access: MemoryAccess);

    fn set_enabled(&mut self, _enabled: bool, _secure: bool) {}

    fn maintenance(&mut self, _op: CacheOp, _address: u64, _secure: bool) -> i32 {
        -1
    }
}

#[derive(Clone, Debug)]
struct CacheEntry {
    region: u32,
    line: u64,
    valid: bool,
    dirty: bool,
    data: Vec<u8>,
}

#[derive(Clone, Debug)]
struct CacheRegion {
    id: u32,
    base: u64,
    size: u64,
    backing: Vec<u8>,
}

/// Functional direct-mapped write-back, write-allocate data cache.
///
/// Each region has its own backing memory.  Cache lines are indexed by
/// `(offset / line_size) % line_count` and tagged with the region id and line
/// number.  The cache starts disabled with zeroed backing memory and invalid
/// lines.
#[derive(Debug)]
pub struct FunctionalCache {
    line_size: usize,
    line_count: usize,
    entries: Vec<CacheEntry>,
    regions: Vec<CacheRegion>,
    enabled: bool,
}

impl FunctionalCache {
    /// Create an empty cache with the requested power-of-two line size and
    /// nonzero direct-mapped line count.
    pub fn new(line_size: usize, line_count: usize) -> Result<Self> {
        if line_size == 0 || !line_size.is_power_of_two() {
            return Err(ExtensionError::new(
                "cache line size must be a nonzero power of two",
            ));
        }
        if line_count == 0 {
            return Err(ExtensionError::new("cache line count must be nonzero"));
        }
        if line_count.checked_mul(line_size).is_none() {
            return Err(ExtensionError::new("cache geometry is too large"));
        }

        let entries = (0..line_count)
            .map(|_| CacheEntry {
                region: 0,
                line: 0,
                valid: false,
                dirty: false,
                data: vec![0; line_size],
            })
            .collect();
        Ok(Self {
            line_size,
            line_count,
            entries,
            regions: Vec::new(),
            enabled: false,
        })
    }

    /// Create a cache containing one already-mapped region.
    pub fn with_region(
        region: u32,
        base: u64,
        size: u64,
        line_size: usize,
        line_count: usize,
    ) -> Result<Self> {
        let mut cache = Self::new(line_size, line_count)?;
        cache.add_region(region, base, size)?;
        Ok(cache)
    }

    /// Add a zero-initialized cacheable region at guest physical `base`.
    pub fn add_region(&mut self, region: u32, base: u64, size: u64) -> Result<()> {
        if size == 0 {
            return Err(ExtensionError::new("cacheable region size must be nonzero"));
        }
        let end = base
            .checked_add(size)
            .ok_or_else(|| ExtensionError::new("cacheable region address overflow"))?;
        let size_usize = usize::try_from(size)
            .map_err(|_| ExtensionError::new("cacheable region is too large"))?;
        if self.regions.iter().any(|existing| existing.id == region) {
            return Err(ExtensionError::new(format!(
                "cache region {region} is already defined"
            )));
        }
        if self
            .regions
            .iter()
            .any(|existing| base < existing.base + existing.size && existing.base < end)
        {
            return Err(ExtensionError::new(
                "cacheable region overlaps an existing region",
            ));
        }

        self.regions.push(CacheRegion {
            id: region,
            base,
            size,
            backing: vec![0; size_usize],
        });
        Ok(())
    }

    /// Zero all backing memory, invalidate every line and disable the cache.
    pub fn reset(&mut self) {
        for region in &mut self.regions {
            region.backing.fill(0);
        }
        for entry in &mut self.entries {
            entry.region = 0;
            entry.line = 0;
            entry.valid = false;
            entry.dirty = false;
            entry.data.fill(0);
        }
        self.enabled = false;
    }

    pub fn is_enabled(&self) -> bool {
        self.enabled
    }

    pub fn set_enabled(&mut self, enabled: bool, _secure: bool) {
        self.enabled = enabled;
    }

    /// CPU read through the cache.  Disabled accesses bypass cache state.
    pub fn cpu_read(&mut self, region: u32, offset: u64, size: u32) -> u64 {
        if !Self::size_valid(size) {
            return 0;
        }
        let Some(region_index) = self.region_index(region) else {
            return 0;
        };
        if !self.range_valid(region_index, offset, size) {
            return 0;
        }
        if !self.enabled {
            return self.read_backing(region_index, offset, size);
        }

        let mut bytes = [0u8; MAX_ACCESS_SIZE];
        let mut consumed = 0;
        let mut current = offset;
        let mut remaining = size as usize;
        let line_size = self.line_size as u64;

        while remaining > 0 {
            let line = current / line_size;
            let within = (current % line_size) as usize;
            let chunk = remaining.min(self.line_size - within);
            let entry_index = self.ensure_line(region_index, line);
            let entry = &self.entries[entry_index];

            bytes[consumed..consumed + chunk].copy_from_slice(&entry.data[within..within + chunk]);
            consumed += chunk;
            current += chunk as u64;
            remaining -= chunk;
        }
        u64::from_le_bytes(bytes)
    }

    /// CPU write through the cache using write-allocate when enabled.
    pub fn cpu_write(&mut self, region: u32, offset: u64, value: u64, size: u32) {
        if !Self::size_valid(size) {
            return;
        }
        let Some(region_index) = self.region_index(region) else {
            return;
        };
        if !self.range_valid(region_index, offset, size) {
            return;
        }
        if !self.enabled {
            self.write_backing(region_index, offset, value, size);
            return;
        }

        let value_bytes = value.to_le_bytes();
        let mut consumed = 0;
        let mut current = offset;
        let mut remaining = size as usize;
        let line_size = self.line_size as u64;

        while remaining > 0 {
            let line = current / line_size;
            let within = (current % line_size) as usize;
            let chunk = remaining.min(self.line_size - within);
            let entry_index = self.ensure_line(region_index, line);
            let entry = &mut self.entries[entry_index];

            entry.data[within..within + chunk]
                .copy_from_slice(&value_bytes[consumed..consumed + chunk]);
            entry.dirty = true;
            consumed += chunk;
            current += chunk as u64;
            remaining -= chunk;
        }
    }

    /// DMA read directly from backing memory.
    pub fn dma_read(&self, region: u32, offset: u64, size: u32) -> u64 {
        if !Self::size_valid(size) {
            return 0;
        }
        let Some(region_index) = self.region_index(region) else {
            return 0;
        };
        if !self.range_valid(region_index, offset, size) {
            return 0;
        }
        self.read_backing(region_index, offset, size)
    }

    /// DMA write directly to backing memory without touching cache lines.
    pub fn dma_write(&mut self, region: u32, offset: u64, value: u64, size: u32) {
        if !Self::size_valid(size) {
            return;
        }
        let Some(region_index) = self.region_index(region) else {
            return;
        };
        if !self.range_valid(region_index, offset, size) {
            return;
        }
        self.write_backing(region_index, offset, value, size);
    }

    /// Perform a by-address cache maintenance operation.
    ///
    /// Set/way operations are unsupported by this functional model and return
    /// -1, matching the ABI convention for an unsupported operation.
    pub fn maintenance(&mut self, op: CacheOp, address: u64, _secure: bool) -> i32 {
        match op {
            CacheOp::Clean | CacheOp::Invalidate | CacheOp::CleanInvalidate => {
                let Some((region_index, offset)) = self.region_for_address(address) else {
                    return 0;
                };
                let region_id = self.regions[region_index].id;
                let line = offset / self.line_size as u64;
                let entry_index = (line % self.line_count as u64) as usize;
                let matches = {
                    let entry = &self.entries[entry_index];
                    entry.valid && entry.region == region_id && entry.line == line
                };
                if !matches {
                    return 0;
                }
                match op {
                    CacheOp::Clean => self.write_back_entry(entry_index),
                    CacheOp::Invalidate => {
                        let entry = &mut self.entries[entry_index];
                        entry.valid = false;
                        entry.dirty = false;
                    }
                    CacheOp::CleanInvalidate => {
                        self.write_back_entry(entry_index);
                        let entry = &mut self.entries[entry_index];
                        entry.valid = false;
                        entry.dirty = false;
                    }
                    _ => unreachable!(),
                }
                0
            }
            CacheOp::CleanSetWay | CacheOp::InvalidateSetWay | CacheOp::CleanInvalidateSetWay => -1,
        }
    }

    fn size_valid(size: u32) -> bool {
        matches!(size, 1 | 2 | 4 | 8)
    }

    fn region_index(&self, region: u32) -> Option<usize> {
        self.regions.iter().position(|entry| entry.id == region)
    }

    fn range_valid(&self, region_index: usize, offset: u64, size: u32) -> bool {
        let region = &self.regions[region_index];
        offset
            .checked_add(size as u64)
            .is_some_and(|end| end <= region.size)
    }

    fn read_backing(&self, region_index: usize, offset: u64, size: u32) -> u64 {
        let region = &self.regions[region_index];
        let start = offset as usize;
        let len = size as usize;
        let mut bytes = [0u8; MAX_ACCESS_SIZE];

        bytes[..len].copy_from_slice(&region.backing[start..start + len]);
        u64::from_le_bytes(bytes)
    }

    fn write_backing(&mut self, region_index: usize, offset: u64, value: u64, size: u32) {
        let region = &mut self.regions[region_index];
        let start = offset as usize;
        let len = size as usize;
        let value_bytes = value.to_le_bytes();

        region.backing[start..start + len].copy_from_slice(&value_bytes[..len]);
    }

    fn region_for_address(&self, address: u64) -> Option<(usize, u64)> {
        self.regions.iter().enumerate().find_map(|(index, region)| {
            if address >= region.base && address - region.base < region.size {
                Some((index, address - region.base))
            } else {
                None
            }
        })
    }

    fn write_back_entry(&mut self, entry_index: usize) {
        let entry = &self.entries[entry_index];
        if !entry.valid || !entry.dirty {
            return;
        }
        let region_id = entry.region;
        let line = entry.line;
        let line_size = self.line_size as u64;
        let Some(line_start) = line.checked_mul(line_size) else {
            self.entries[entry_index].dirty = false;
            return;
        };
        let Some(region_index) = self.regions.iter().position(|r| r.id == region_id) else {
            self.entries[entry_index].dirty = false;
            return;
        };
        let region = &mut self.regions[region_index];
        let Ok(start) = usize::try_from(line_start) else {
            self.entries[entry_index].dirty = false;
            return;
        };
        if start >= region.backing.len() {
            self.entries[entry_index].dirty = false;
            return;
        }
        let end = (start + self.line_size).min(region.backing.len());
        let len = end - start;
        let entry = &self.entries[entry_index];

        region.backing[start..end].copy_from_slice(&entry.data[..len]);
        self.entries[entry_index].dirty = false;
    }

    fn ensure_line(&mut self, region_index: usize, line: u64) -> usize {
        let entry_index = (line % self.line_count as u64) as usize;
        let region_id = self.regions[region_index].id;
        {
            let entry = &self.entries[entry_index];
            if entry.valid && entry.region == region_id && entry.line == line {
                return entry_index;
            }
        }
        if self.entries[entry_index].valid && self.entries[entry_index].dirty {
            self.write_back_entry(entry_index);
        }

        let line_size = self.line_size;
        let line_start = line.checked_mul(line_size as u64);
        let entry = &mut self.entries[entry_index];
        entry.data.fill(0);
        if let Some(start) = line_start.and_then(|value| usize::try_from(value).ok()) {
            let region = &self.regions[region_index];
            if start < region.backing.len() {
                let end = (start + line_size).min(region.backing.len());
                let len = end - start;
                entry.data[..len].copy_from_slice(&region.backing[start..end]);
            }
        }
        entry.region = region_id;
        entry.line = line;
        entry.valid = true;
        entry.dirty = false;
        entry_index
    }
}

impl CacheController for FunctionalCache {
    fn read(&mut self, region: u32, offset: u64, size: u32, access: MemoryAccess) -> u64 {
        match access {
            MemoryAccess::Cpu => self.cpu_read(region, offset, size),
            MemoryAccess::Dma => self.dma_read(region, offset, size),
        }
    }

    fn write(&mut self, region: u32, offset: u64, value: u64, size: u32, access: MemoryAccess) {
        match access {
            MemoryAccess::Cpu => self.cpu_write(region, offset, value, size),
            MemoryAccess::Dma => self.dma_write(region, offset, value, size),
        }
    }

    fn set_enabled(&mut self, enabled: bool, secure: bool) {
        FunctionalCache::set_enabled(self, enabled, secure);
    }

    fn maintenance(&mut self, op: CacheOp, address: u64, secure: bool) -> i32 {
        FunctionalCache::maintenance(self, op, address, secure)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const BASE: u64 = 0x2000_0000;
    const LINE_SIZE: usize = 8;
    const LINE_COUNT: usize = 2;

    fn cache() -> FunctionalCache {
        FunctionalCache::with_region(0, BASE, 64, LINE_SIZE, LINE_COUNT).unwrap()
    }

    #[test]
    fn disabled_bypass_does_not_allocate_or_change_lines() {
        let mut cache = cache();

        assert!(!cache.is_enabled());
        cache.cpu_write(0, 0, 0x1122_3344, 4);
        assert_eq!(cache.dma_read(0, 0, 4), 0x1122_3344);
        assert!(cache.cpu_read(0, 0, 4) == 0x1122_3344);
        assert!(cache
            .entries
            .iter()
            .all(|entry| !entry.valid && !entry.dirty));
        assert_eq!(cache.dma_read(0, 0, 4), 0x1122_3344);

        cache.set_enabled(true, false);
        assert_eq!(cache.cpu_read(0, 0, 4), 0x1122_3344);
        assert!(cache
            .entries
            .iter()
            .any(|entry| entry.valid && !entry.dirty));
    }

    #[test]
    fn clean_writes_back_dirty_line_and_leaves_it_valid() {
        let mut cache = cache();
        cache.set_enabled(true, false);
        cache.cpu_write(0, 0, 0x1122_3344, 4);

        assert_eq!(cache.dma_read(0, 0, 4), 0);
        assert!(cache.entries[0].valid && cache.entries[0].dirty);

        assert_eq!(cache.maintenance(CacheOp::Clean, BASE, false), 0);
        assert_eq!(cache.dma_read(0, 0, 4), 0x1122_3344);
        assert!(cache.entries[0].valid && !cache.entries[0].dirty);
    }

    #[test]
    fn invalidate_discards_dirty_data_without_write_back() {
        let mut cache = cache();
        cache.set_enabled(true, false);
        cache.cpu_write(0, 0, 0xaabb_ccdd, 4);

        assert_eq!(cache.dma_read(0, 0, 4), 0);
        assert_eq!(cache.maintenance(CacheOp::Invalidate, BASE, false), 0);
        assert!(!cache.entries[0].valid && !cache.entries[0].dirty);
        assert_eq!(cache.dma_read(0, 0, 4), 0);
        assert_eq!(cache.cpu_read(0, 0, 4), 0);
    }

    #[test]
    fn direct_mapped_eviction_writes_back_dirty_line() {
        let mut cache = cache();
        cache.set_enabled(true, false);
        cache.cpu_write(0, 0, 0x0102_0304, 4);

        assert_eq!(cache.dma_read(0, 0, 4), 0);
        assert_eq!(cache.cpu_read(0, 16, 4), 0);

        assert_eq!(cache.dma_read(0, 0, 4), 0x0102_0304);
        let evicted = &cache.entries[0];
        assert!(evicted.valid && !evicted.dirty);
        assert_eq!(evicted.line, 2);
    }

    #[test]
    fn partial_and_cross_line_accesses_preserve_byte_order() {
        let mut cache = cache();
        cache.set_enabled(true, false);

        cache.cpu_write(0, 6, 0x1122_3344, 4);
        assert_eq!(cache.cpu_read(0, 6, 4), 0x1122_3344);
        assert_eq!(cache.cpu_read(0, 6, 1), 0x44);
        assert_eq!(cache.cpu_read(0, 7, 1), 0x33);
        assert_eq!(cache.cpu_read(0, 8, 2), 0x1122);
        assert!(cache.entries[0].dirty);
        assert!(cache.entries[1].dirty);

        assert_eq!(cache.dma_read(0, 6, 4), 0);
        assert_eq!(cache.maintenance(CacheOp::Clean, BASE + 6, false), 0);
        assert_eq!(cache.dma_read(0, 6, 2), 0x3344);
        assert_eq!(cache.maintenance(CacheOp::Clean, BASE + 8, false), 0);
        assert_eq!(cache.dma_read(0, 8, 2), 0x1122);
        assert_eq!(cache.dma_read(0, 6, 4), 0x1122_3344);
    }

    #[test]
    fn dma_access_does_not_clean_or_invalidate_cached_line() {
        let mut cache = cache();
        cache.dma_write(0, 0, 0x1111_1111, 4);
        cache.set_enabled(true, false);
        assert_eq!(cache.cpu_read(0, 0, 4), 0x1111_1111);

        cache.dma_write(0, 0, 0x2222_2222, 4);
        assert_eq!(cache.dma_read(0, 0, 4), 0x2222_2222);
        assert_eq!(cache.cpu_read(0, 0, 4), 0x1111_1111);

        assert_eq!(cache.maintenance(CacheOp::Invalidate, BASE, false), 0);
        assert_eq!(cache.cpu_read(0, 0, 4), 0x2222_2222);
    }

    #[test]
    fn reset_zeros_backing_invalidates_lines_and_disables_cache() {
        let mut cache = cache();
        cache.set_enabled(true, false);
        cache.dma_write(0, 0, 0x1234_5678, 4);
        assert_eq!(cache.cpu_read(0, 0, 4), 0x1234_5678);

        cache.reset();
        assert!(!cache.is_enabled());
        assert!(cache
            .entries
            .iter()
            .all(|entry| !entry.valid && !entry.dirty));
        assert_eq!(cache.dma_read(0, 0, 4), 0);
        assert_eq!(cache.cpu_read(0, 0, 4), 0);
    }
}
