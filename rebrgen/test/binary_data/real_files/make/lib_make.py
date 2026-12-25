# Writes Zstandard and LZ4 frames with the libraries libzstd and liblz4 (through
# ctypes; no Python package needed).
# usage: python lib_make.py <out dir>
import ctypes, os, sys

d = sys.argv[1]


def w(name, b):
    open(os.path.join(d, name), "wb").write(b)


zstd = ctypes.CDLL("libzstd.so.1")
zstd.ZSTD_compressBound.restype = ctypes.c_size_t
zstd.ZSTD_compressBound.argtypes = [ctypes.c_size_t]
zstd.ZSTD_isError.argtypes = [ctypes.c_size_t]
zstd.ZSTD_createCCtx.restype = ctypes.c_void_p
zstd.ZSTD_freeCCtx.argtypes = [ctypes.c_void_p]
zstd.ZSTD_CCtx_setParameter.restype = ctypes.c_size_t
zstd.ZSTD_CCtx_setParameter.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
zstd.ZSTD_compress2.restype = ctypes.c_size_t
zstd.ZSTD_compress2.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t]
ZSTD_c_compressionLevel, ZSTD_c_checksumFlag, ZSTD_c_contentSizeFlag = 100, 201, 200


def zstd_compress(src, level=3, checksum=False, content_size=True):
    cctx = zstd.ZSTD_createCCtx()
    try:
        zstd.ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, level)
        zstd.ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, int(checksum))
        zstd.ZSTD_CCtx_setParameter(cctx, ZSTD_c_contentSizeFlag, int(content_size))
        cap = zstd.ZSTD_compressBound(len(src))
        dst = ctypes.create_string_buffer(cap)
        n = zstd.ZSTD_compress2(cctx, dst, cap, src, len(src))
        if zstd.ZSTD_isError(n):
            raise RuntimeError("ZSTD_compress2 failed")
        return dst.raw[:n]
    finally:
        zstd.ZSTD_freeCCtx(cctx)


text = b"brgen generates encoders and decoders of binary formats. " * 8
w("text.zst", zstd_compress(text))  # a compressed block
w("short.zst", zstd_compress(b"brgen"))  # too short to compress: a raw block
# a run of one byte: libzstd does not make the first block an RLE block, so the run is
# longer than one block (128 KB); the second block is an RLE block
w("run.zst", zstd_compress(b"a" * 200000))
w("text_checksum.zst", zstd_compress(text, checksum=True))  # Content_Checksum after the last block
w("text_no_size.zst", zstd_compress(text, content_size=False))  # no Frame_Content_Size


lz4 = ctypes.CDLL("liblz4.so.1")


class FrameInfo(ctypes.Structure):
    _fields_ = [("blockSizeID", ctypes.c_int), ("blockMode", ctypes.c_int), ("contentChecksumFlag", ctypes.c_int),
                ("frameType", ctypes.c_int), ("contentSize", ctypes.c_ulonglong), ("dictID", ctypes.c_uint),
                ("blockChecksumFlag", ctypes.c_int)]


class Preferences(ctypes.Structure):
    _fields_ = [("frameInfo", FrameInfo), ("compressionLevel", ctypes.c_int), ("autoFlush", ctypes.c_uint),
                ("favorDecSpeed", ctypes.c_uint), ("reserved", ctypes.c_uint * 3)]


lz4.LZ4F_compressFrameBound.restype = ctypes.c_size_t
lz4.LZ4F_compressFrameBound.argtypes = [ctypes.c_size_t, ctypes.c_void_p]
lz4.LZ4F_compressFrame.restype = ctypes.c_size_t
lz4.LZ4F_compressFrame.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
lz4.LZ4F_isError.argtypes = [ctypes.c_size_t]


def lz4_compress(src, **frame_info):
    prefs = Preferences()
    for k, v in frame_info.items():
        setattr(prefs.frameInfo, k, v)
    cap = lz4.LZ4F_compressFrameBound(len(src), ctypes.byref(prefs))
    dst = ctypes.create_string_buffer(cap)
    n = lz4.LZ4F_compressFrame(dst, cap, src, len(src), ctypes.byref(prefs))
    if lz4.LZ4F_isError(n):
        raise RuntimeError("LZ4F_compressFrame failed")
    return dst.raw[:n]


w("text.lz4", lz4_compress(text))  # defaults: 64 KB blocks, linked, no checksums, no content size
w("short.lz4", lz4_compress(b"brgen"))  # too short to compress: an uncompressed block (the top bit of its size)
# Content Size and independent blocks (liblz4 lowers the 4 MB block size asked for to 64 KB
# for so short an input)
w("text_size_independent.lz4", lz4_compress(text, contentSize=len(text), blockMode=1, blockSizeID=7))
w("text_checksums.lz4", lz4_compress(text, contentChecksumFlag=1, blockChecksumFlag=1))  # a block checksum and a content checksum
w("text_content_checksum.lz4", lz4_compress(text, contentChecksumFlag=1))  # a content checksum only
