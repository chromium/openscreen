// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Zero-copy, panic-free byte slice `Reader` for Cast Streaming wire-format
//! parsing.

/// Zero-copy, panic-free byte slice cursor for wire-format parsing.
///
/// Note: While `std::io::Cursor<&[u8]>` provides standard stream-oriented
/// seeking and reading, it lacks built-in big-endian primitive extraction
/// and zero-copy sub-slice borrowing (`&'a [u8]`) without custom extension
/// traits. `Reader` is a lightweight, self-contained slice cursor tailored
/// specifically for packet parsing with native `usize` offsets, checked
/// big-endian decoding, and bounded `sub_reader`s.
#[derive(Clone, Copy)]
pub(crate) struct Reader<'a> {
    data: &'a [u8],
    offset: usize,
}

impl<'a> Reader<'a> {
    #[inline]
    pub(crate) const fn new(data: &'a [u8]) -> Self {
        Self { data, offset: 0 }
    }

    #[inline]
    pub(crate) const fn remaining(&self) -> usize {
        self.data.len().saturating_sub(self.offset)
    }

    #[inline]
    pub(crate) const fn is_empty(&self) -> bool {
        self.remaining() == 0
    }

    #[inline]
    pub(crate) const fn offset(&self) -> usize {
        self.offset
    }

    #[inline]
    pub(crate) const fn peek_u8(&self) -> Option<u8> {
        if self.offset < self.data.len() {
            Some(self.data[self.offset])
        } else {
            None
        }
    }

    #[inline]
    pub(crate) fn read_u8(&mut self) -> Option<u8> {
        let &b = self.data.get(self.offset)?;
        self.offset += 1;
        Some(b)
    }

    #[inline]
    pub(crate) fn read_slice(&mut self, len: usize) -> Option<&'a [u8]> {
        let end = self.offset.checked_add(len)?;
        let slice = self.data.get(self.offset..end)?;
        self.offset = end;
        Some(slice)
    }

    #[inline]
    fn read_array<const N: usize>(&mut self) -> Option<[u8; N]> {
        let slice = self.read_slice(N)?;
        slice.try_into().ok()
    }

    #[inline]
    pub(crate) fn read_u16_be(&mut self) -> Option<u16> {
        self.read_array().map(u16::from_be_bytes)
    }

    #[inline]
    pub(crate) fn read_u32_be(&mut self) -> Option<u32> {
        self.read_array().map(u32::from_be_bytes)
    }

    #[inline]
    pub(crate) fn read_u64_be(&mut self) -> Option<u64> {
        self.read_array().map(u64::from_be_bytes)
    }

    #[inline]
    pub(crate) fn sub_reader(&mut self, len: usize) -> Option<Reader<'a>> {
        let slice = self.read_slice(len)?;
        Some(Reader::new(slice))
    }
}
