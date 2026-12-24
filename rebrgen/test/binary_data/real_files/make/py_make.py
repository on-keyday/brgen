# Writes small files with the encoders of the Python standard library.
# usage: python py_make.py <out dir>
import bz2, gzip, io, lzma, os, struct, sys, wave, zlib
d = sys.argv[1]
def w(name, b): open(os.path.join(d, name), "wb").write(b)
text = b"hello, brgen\n" * 3
# gzip with a file name and a fixed mtime (FNAME set)
b = io.BytesIO()
with gzip.GzipFile(filename="hello.txt", mode="wb", fileobj=b, mtime=1700000000) as g: g.write(text)
w("hello_name.gz", b.getvalue())
# gzip without a name (gzip.compress leaves FNAME off)
w("hello_noname.gz", gzip.compress(text, mtime=1700000000))
# wav: mono 16-bit 8000 Hz, 8 frames
b = io.BytesIO()
with wave.open(b, "wb") as v:
    v.setnchannels(1); v.setsampwidth(2); v.setframerate(8000)
    v.writeframes(struct.pack("<8h", 0, 1000, 2000, 1000, 0, -1000, -2000, -1000))
w("mono16_8frames.wav", b.getvalue())
w("hello.bz2", bz2.compress(text))
w("hello.xz", lzma.compress(text, format=lzma.FORMAT_XZ, check=lzma.CHECK_CRC32))
# raw deflate: stored block (level 0) and a compressed one
c = zlib.compressobj(0, zlib.DEFLATED, -15); w("hello_stored.deflate", c.compress(text) + c.flush())
c = zlib.compressobj(9, zlib.DEFLATED, -15); w("hello_fixed.deflate", c.compress(text) + c.flush())
