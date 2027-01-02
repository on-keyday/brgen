/*license*/
#pragma once
#include <string>
#include "ebmcodegen/stub/util.hpp"

namespace ebm2rust {
    // A name for the bytes of `target` in the input, if it is an array of a fixed size that another
    // field is read from (`x :T(input = data)`, ADR 0070): such an array is a copy, and x can borrow
    // only from the input.
    std::optional<std::string> fixed_source_slice(auto&& ctx, ebm::ExpressionRef target) {
        auto field = ctx.template get_field<"member.body.id">(target);
        if (!field) {
            return std::nullopt;
        }
        auto& sources = ctx.config().fixed_range_sources;
        if (!sources) {
            sources.emplace();
            for (auto& stmt : ctx.module().module().statements) {
                auto range = stmt.body.sub_byte_range();
                if (!range || range->range_type != ebm::SubByteRangeType::expression || range->stream_type != ebm::StreamType::INPUT) {
                    continue;
                }
                auto kind = ctx.template get_field<"body.type.body.kind">(*range->expression());
                auto source = ctx.template get_field<"member.body.id">(*range->expression());
                if (kind && *kind == ebm::TypeKind::ARRAY && source) {
                    sources->insert(get_id(*source));
                }
            }
        }
        if (!sources->contains(get_id(*field))) {
            return std::nullopt;
        }
        return std::format("tmp{}_bytes", get_id(*field));
    }

    // The input as a subrange with an offset needs it (ADR 0061): a slice for the *_direct functions,
    // and what was read so far for the functions that take a reader.

    // The struct that has the field `whole_input`
    inline bool has_whole_input(auto&& ctx, const ebm::StructDecl& decl) {
        for (auto& field : decl.fields.container) {
            if (ebmcodegen::util::is_whole_input_field(ctx, field)) {
                return true;
            }
        }
        return false;
    }

    inline std::string whole_input_source(bool is_async) {
        std::string src = R"(/// The input from where decode was called, for the data that is found by its offset.
#[derive(Default)]
pub enum BrgenWholeInput<'w> {
    #[default]
    None,
    Slice(&'w [u8]),
    Stream(std::rc::Rc<std::cell::RefCell<BrgenWholeStream<'w>>>),
}

/// A reader and every byte that was read from it.
pub struct BrgenWholeStream<'w> {
    source: Box<dyn @READ@ + 'w>,
    data: Vec<u8>,
}

fn brgen_out_of_input(offset: u64, length: Option<u64>, size: usize) -> Error {
    let needed = offset.saturating_add(length.unwrap_or(0)).saturating_sub(size as u64);
    let length = length.map_or("the bytes".to_string(), |n| format!("{} bytes", n));
    bgn_failure(BgnErrorKind::ShortInput, BgnFailure {
        path: "",
        what: format!("subrange out of the input: {} at offset {}, but the input has {}", length, offset, size).into(),
        offset: None,
        needed,
        source: Some(brgen_mark_whole_input(std::io::Error::new(std::io::ErrorKind::UnexpectedEof, "input ends"))),
    })
}

fn brgen_part_of_input(data: &[u8], offset: u64, length: Option<u64>) -> Result<&[u8], Error> {
    let size = data.len() as u64;
    if offset > size || length.is_some_and(|n| n > size - offset) {
        return Err(brgen_out_of_input(offset, length, data.len()));
    }
    let start = offset as usize;
    Ok(&data[start..length.map_or(data.len(), |n| start + n as usize)])
}

#[allow(dead_code)]
impl<'w> BrgenWholeInput<'w> {
    fn slice_at(&self, offset: u64, length: Option<u64>) -> Result<&'w [u8], Error> {
        match self {
            Self::Slice(data) => brgen_part_of_input(data, offset, length),
            _ => brgen_part_of_input(&[], offset, length),
        }
    }
    /// Reads ahead if the bytes were not read yet, but no more than that. Without a length: to the end.
    @FN@ read_at(&self, offset: u64, length: Option<u64>) -> Result<Vec<u8>, Error> {
        let Self::Stream(stream) = self else {
            return self.slice_at(offset, length).map(|data| data.to_vec());
        };
        let end = match length {
            Some(n) => match offset.checked_add(n).and_then(|end| usize::try_from(end).ok()) {
                Some(end) => Some(end),
                None => return Err(brgen_out_of_input(offset, length, stream.borrow().data.len())),
            },
            None => None,
        };
        @FILL@.map_err(|e| brgen_whole_input_error(bgn_read_error("", e)))?;
        brgen_part_of_input(&stream.borrow().data, offset, length).map(|data| data.to_vec())
    }
}

/// Reads from the bytes that are there already, and then from the source.
pub struct BrgenWholeReader<'w, 'p> {
    stream: std::rc::Rc<std::cell::RefCell<BrgenWholeStream<'w>>>,
    position: &'p mut usize,
    ahead: Vec<u8>,
@SEEK_FIELD@}

)";
        if (!is_async) {
            src += R"(impl BrgenWholeStream<'_> {
    /// Reads until there are `size` bytes, or up to the end.
    fn fill(&mut self, size: Option<usize>) -> std::io::Result<()> {
        while size.map_or(true, |size| self.data.len() < size) {
            let mut chunk = [0u8; 4096];
            let want = size.map_or(chunk.len(), |size| chunk.len().min(size - self.data.len()));
            match self.source.read(&mut chunk[..want]) {
                Ok(0) => break,
                Ok(n) => self.data.extend_from_slice(&chunk[..n]),
                Err(e) if e.kind() == std::io::ErrorKind::Interrupted => {}
                Err(e) => return Err(e),
            }
        }
        Ok(())
    }
}

impl std::io::Read for BrgenWholeReader<'_, '_> {
    fn read(&mut self, buf: &mut [u8]) -> std::io::Result<usize> {
        let mut stream = self.stream.borrow_mut();
        let stream = &mut *stream;
        let rest = stream.data.len().saturating_sub(*self.position);
        let n = if rest == 0 {
            let n = stream.source.read(buf)?;
            stream.data.extend_from_slice(&buf[..n]);
            n
        } else {
            let n = rest.min(buf.len());
            buf[..n].copy_from_slice(&stream.data[*self.position..*self.position + n]);
            n
        };
        *self.position += n;
        Ok(n)
    }
}

impl std::io::BufRead for BrgenWholeReader<'_, '_> {
    fn fill_buf(&mut self) -> std::io::Result<&[u8]> {
        let mut stream = self.stream.borrow_mut();
        stream.fill(Some(*self.position + 1))?;
        let rest = &stream.data[*self.position..];
        self.ahead.clear();
        self.ahead.extend_from_slice(&rest[..rest.len().min(4096)]);
        Ok(&self.ahead)
    }
    fn consume(&mut self, amount: usize) {
        *self.position += amount;
    }
}

impl std::io::Seek for BrgenWholeReader<'_, '_> {
    fn seek(&mut self, to: std::io::SeekFrom) -> std::io::Result<u64> {
        let mut stream = self.stream.borrow_mut();
        let position = match to {
            std::io::SeekFrom::Start(n) => i64::try_from(n).ok(),
            std::io::SeekFrom::Current(n) => (*self.position as i64).checked_add(n),
            std::io::SeekFrom::End(n) => {
                stream.fill(None)?;
                (stream.data.len() as i64).checked_add(n)
            }
        };
        match position.and_then(|n| usize::try_from(n).ok()) {
            Some(n) => {
                stream.fill(Some(n))?;
                *self.position = n.min(stream.data.len());
                Ok(*self.position as u64)
            }
            None => Err(std::io::Error::new(std::io::ErrorKind::InvalidInput, "position out of range")),
        }
    }
}
)";
        }
        else {
            src += R"(impl BrgenWholeStream<'_> {
    /// Reads until there are `size` bytes, or up to the end.
    fn poll_fill(&mut self, cx: &mut std::task::Context<'_>, size: Option<usize>) -> std::task::Poll<std::io::Result<()>> {
        while size.map_or(true, |size| self.data.len() < size) {
            let mut chunk = [0u8; 4096];
            let want = size.map_or(chunk.len(), |size| chunk.len().min(size - self.data.len()));
            let mut buf = tokio::io::ReadBuf::new(&mut chunk[..want]);
            std::task::ready!(std::pin::Pin::new(&mut *self.source).poll_read(cx, &mut buf))?;
            if buf.filled().is_empty() {
                break;
            }
            self.data.extend_from_slice(buf.filled());
        }
        std::task::Poll::Ready(Ok(()))
    }
}

impl tokio::io::AsyncRead for BrgenWholeReader<'_, '_> {
    fn poll_read(self: std::pin::Pin<&mut Self>, cx: &mut std::task::Context<'_>, buf: &mut tokio::io::ReadBuf<'_>) -> std::task::Poll<std::io::Result<()>> {
        let this = self.get_mut();
        let mut stream = this.stream.borrow_mut();
        let stream = &mut *stream;
        let before = buf.filled().len();
        let rest = stream.data.len().saturating_sub(*this.position);
        if rest == 0 {
            std::task::ready!(std::pin::Pin::new(&mut *stream.source).poll_read(cx, buf))?;
            stream.data.extend_from_slice(&buf.filled()[before..]);
        } else {
            let n = rest.min(buf.remaining());
            buf.put_slice(&stream.data[*this.position..*this.position + n]);
        }
        *this.position += buf.filled().len() - before;
        std::task::Poll::Ready(Ok(()))
    }
}

impl tokio::io::AsyncBufRead for BrgenWholeReader<'_, '_> {
    fn poll_fill_buf(self: std::pin::Pin<&mut Self>, cx: &mut std::task::Context<'_>) -> std::task::Poll<std::io::Result<&[u8]>> {
        let this = self.get_mut();
        let mut stream = this.stream.borrow_mut();
        std::task::ready!(stream.poll_fill(cx, Some(*this.position + 1)))?;
        let rest = &stream.data[*this.position..];
        this.ahead.clear();
        this.ahead.extend_from_slice(&rest[..rest.len().min(4096)]);
        std::task::Poll::Ready(Ok(&this.ahead))
    }
    fn consume(self: std::pin::Pin<&mut Self>, amount: usize) {
        *self.get_mut().position += amount;
    }
}

impl tokio::io::AsyncSeek for BrgenWholeReader<'_, '_> {
    fn start_seek(self: std::pin::Pin<&mut Self>, to: std::io::SeekFrom) -> std::io::Result<()> {
        self.get_mut().seek_to = Some(to);
        Ok(())
    }
    fn poll_complete(self: std::pin::Pin<&mut Self>, cx: &mut std::task::Context<'_>) -> std::task::Poll<std::io::Result<u64>> {
        let this = self.get_mut();
        let mut stream = this.stream.borrow_mut();
        let position = match this.seek_to {
            None => return std::task::Poll::Ready(Ok(*this.position as u64)),
            Some(std::io::SeekFrom::Start(n)) => i64::try_from(n).ok(),
            Some(std::io::SeekFrom::Current(n)) => (*this.position as i64).checked_add(n),
            Some(std::io::SeekFrom::End(n)) => {
                std::task::ready!(stream.poll_fill(cx, None))?;
                (stream.data.len() as i64).checked_add(n)
            }
        };
        let Some(position) = position.and_then(|n| usize::try_from(n).ok()) else {
            this.seek_to = None;
            return std::task::Poll::Ready(Err(std::io::Error::new(std::io::ErrorKind::InvalidInput, "position out of range")));
        };
        std::task::ready!(stream.poll_fill(cx, Some(position)))?;
        this.seek_to = None;
        *this.position = position.min(stream.data.len());
        std::task::Poll::Ready(Ok(*this.position as u64))
    }
}
)";
        }
        auto put = [&](std::string_view from, std::string_view to) {
            for (auto at = src.find(from); at != std::string::npos; at = src.find(from, at + to.size())) {
                src.replace(at, from.size(), to);
            }
        };
        put("@READ@", is_async ? "tokio::io::AsyncRead + Unpin" : "std::io::Read");
        put("@FN@", is_async ? "async fn" : "fn");
        put("@FILL@", is_async ? "std::future::poll_fn(|cx| stream.borrow_mut().poll_fill(cx, end)).await" : "stream.borrow_mut().fill(end)");
        put("@SEEK_FIELD@", is_async ? "    seek_to: Option<std::io::SeekFrom>,\n" : "");
        return src;
    }
}  // namespace ebm2rust
