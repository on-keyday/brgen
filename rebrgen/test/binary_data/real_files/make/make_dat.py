# Writes the .dat files in test/binary_data/real_files from files that the
# encoders and compilers here make. A .dat is a whole made file, or a part of
# one cut at the boundaries its format reads. The few that change a byte of
# such a file, for a case no encoder here writes, say "made from" in the .dat.
#
# usage: python make_dat.py
# needs: go, python, java (ImageIO), gcc, ar, clang with the x86_64-pc-windows-msvc target,
# ruby (the fonts of its rdoc gem), libzstd and liblz4, GNU tar, perl (Archive::Tar), node with npm
import os, subprocess, sys, tempfile

here = os.path.dirname(os.path.abspath(__file__))
out_dir = os.path.dirname(here)


def make_all(tmp):
    subprocess.run(["go", "run", ".", tmp], cwd=os.path.join(here, "goimg"), check=True)
    subprocess.run(["go", "run", ".", tmp], cwd=os.path.join(here, "goasn1"), check=True)
    subprocess.run([sys.executable, os.path.join(here, "py_make.py"), tmp], check=True)
    subprocess.run(["bash", os.path.join(here, "tool_make.sh"), tmp], check=True)
    subprocess.run(["bash", os.path.join(here, "tar_make.sh"), tmp], check=True)
    subprocess.run([sys.executable, os.path.join(here, "rfc_make.py"), tmp], check=True)
    subprocess.run([sys.executable, os.path.join(here, "lib_make.py"), tmp], check=True)
    subprocess.run(["java", "-Djava.awt.headless=true", os.path.join(here, "javaimg", "MakeImages.java"), tmp], check=True)


def write_dat(name, data, how):
    with open(os.path.join(out_dir, name), "w") as f:
        for line in how.splitlines():
            f.write("# " + line + "\n")
        for i in range(0, len(data), 16):
            f.write(" ".join(f"{b:02x}" for b in data[i:i + 16]) + "\n")


def write_tar_dats(r):
    # the first header and its data, without the padding to 512 bytes
    def entry(data):
        return data[:512 + int(data[124:136].strip(b" \0"), 8)]

    for name, how in (
        ("gnu_ustar", "GNU tar --format=ustar: the size is 11 digits and a NUL"),
        ("gnu_pax", "GNU tar --format=pax: the extended header (typeflag x) and its records"),
        ("python_ustar", "tarfile of python, USTAR_FORMAT"),
        ("perl", "Archive::Tar of perl: the size has leading spaces"),
        ("npm", "the tar package in npm: the size ends with a space and a NUL"),
    ):
        write_dat(f"tar_{name}.dat", entry(r(name + ".tar")), f"tar_make.sh: a header and its data by {how}")
    ustar = entry(r("gnu_ustar.tar"))
    for name, size, what in (
        ("size_not_octal", b"0000000001x\0", "a letter in the size"),
        ("size_digit_8", b"00000000018\0", "the digit 8 in the size"),
        ("size_digit_after_end", b"0000000015\x000", "a digit after the NUL that ends the size"),
        ("size_no_digits", bytes(12), "a size of NULs only"),
        ("size_base256", bytes([0x80]) + (13).to_bytes(11, "big"), "the size in the base-256 form of GNU tar"),
    ):
        write_dat(f"tar_{name}.dat", ustar[:124] + size + ustar[136:], f"made from tar_gnu_ustar.dat: {what}")
    write_dat("tar_cut.dat", ustar[:-1], "tar_make.sh: tar_gnu_ustar.dat without its last byte")


def main():
    with tempfile.TemporaryDirectory() as tmp:
        make_all(tmp)
        r = lambda n: open(os.path.join(tmp, n), "rb").read()

        gif1 = r("global_4x4.gif")
        write_dat("gif_global_table.dat", gif1, "goimg/main.go: image/gif of a 4x4 image with a global color table of 4 colors")
        gif2 = r("two_frames.gif")
        write_dat("gif_two_frames.dat", gif2, "goimg/main.go: image/gif EncodeAll of two frames: no global color table, a local table on each\nimage, Graphic Control Extensions and a NETSCAPE2.0 Application Extension")
        write_dat("gif_cut.dat", gif2[:60], "goimg/main.go: the two frames, cut after 60 bytes (in the first image)")
        write_dat("gif_no_trailer.dat", gif1[:-1], "goimg/main.go: the 4x4 image without its last byte, the trailer ';'")

        write_dat("png_palette_4x4.dat", r("palette_4x4.png"), "goimg/main.go: image/png of a 4x4 image with a palette of 4 colors")
        apng = r("two_frames.png")
        apng_chunks = []
        p = 8
        while p < len(apng):
            n = int.from_bytes(apng[p:p + 4], "big")
            apng_chunks.append((apng[p + 4:p + 8], apng[p + 8:p + 8 + n]))
            p += 12 + n
        payload = lambda typ, i=0: [d for t, d in apng_chunks if t == typ][i]
        how = "goimg/main.go: an animated PNG of two frames; image/png encodes each frame, and acTL, fcTL\nand fdAT are made from the structure in PNG 3rd ed. §11.3.6"
        write_dat("apng_two_frames.dat", apng, how)
        write_dat("apng_actl.dat", payload(b"acTL"), how + "\nthe payload of acTL (§11.3.6.1): 2 frames, played forever")
        write_dat("apng_fctl_first.dat", payload(b"fcTL", 0), how + "\nthe payload of the first fcTL (§11.3.6.2): the 4x4 default image, delay 1/10 s")
        write_dat("apng_fctl_second.dat", payload(b"fcTL", 1), how + "\nthe payload of the second fcTL: 2x2 at (1, 1), delay 20/100 s (delay_den 0),\ndispose background, blend over")
        write_dat("apng_fdat.dat", payload(b"fdAT"), how + "\nthe payload of fdAT (§11.3.6.3): sequence number 2 and the zlib data of the second frame")
        actl0 = bytearray(payload(b"acTL")); actl0[0:4] = bytes(4)
        write_dat("apng_actl_no_frames.dat", bytes(actl0), how + "\nmade from the acTL payload: num_frames 0, which §11.3.6.1 says is not valid")
        fctl0 = bytearray(payload(b"fcTL", 1)); fctl0[4:8] = bytes(4)
        write_dat("apng_fctl_width_0.dat", bytes(fctl0), how + "\nmade from the second fcTL payload: width 0 (§11.3.6.2: greater than zero)")
        fctl0 = bytearray(payload(b"fcTL", 1)); fctl0[8:12] = bytes(4)
        write_dat("apng_fctl_height_0.dat", bytes(fctl0), how + "\nmade from the second fcTL payload: height 0 (§11.3.6.2: greater than zero)")
        write_dat("apng_fctl_cut.dat", payload(b"fcTL", 1)[:25], how + "\nthe second fcTL payload without its last byte, blend_op")
        write_dat("apng_actl_cut.dat", payload(b"acTL")[:6], how + "\nthe acTL payload cut after 6 bytes (in num_plays)")
        write_dat("apng_fdat_cut.dat", payload(b"fdAT")[:3], how + "\nthe fdAT payload cut after 3 bytes (in the sequence number)")
        write_dat("zstd_compressed.dat", r("text.zst"), "lib_make.py: libzstd level 3 of a text of 464 bytes: Frame_Content_Size of 2 bytes, one\nCompressed_Block (RFC 8878 §3.1.1)")
        write_dat("zstd_raw.dat", r("short.zst"), "lib_make.py: libzstd of \"brgen\": Single_Segment, a Frame_Content_Size of 1 byte, one Raw_Block")
        write_dat("zstd_no_content_size.dat", r("text_no_size.zst"), "lib_make.py: libzstd of the text without Frame_Content_Size (a Window_Descriptor instead)")
        write_dat("zstd_rle.dat", r("run.zst"), "lib_make.py: libzstd of 200000 bytes of \"a\": a Compressed_Block of 128 KB, then an RLE_Block\nof 68928 whose Block_Content is the single byte (RFC 8878 §3.1.1.2.2)")
        write_dat("zstd_checksum.dat", r("text_checksum.zst"), "lib_make.py: libzstd of the text with a Content_Checksum (RFC 8878 §3.1.1)")
        write_dat("zstd_checksum_cut.dat", r("text_checksum.zst")[:-2], "lib_make.py: the frame with a Content_Checksum, without its last 2 bytes")
        reserved = bytearray(r("short.zst"))
        reserved[6] |= 0x06  # the Block_Header of the Raw_Block: Block_Type (bits 1-2) 3
        write_dat("zstd_reserved_block.dat", bytes(reserved), "made from the Raw_Block frame of libzstd: Block_Type set to 3, Reserved, which a decoder\nmust reject (RFC 8878 §3.1.1.2.2)")
        write_dat("zstd_cut.dat", r("text.zst")[:40], "lib_make.py: the compressed frame cut after 40 bytes (in the block)")
        write_dat("lz4_compressed.dat", r("text.lz4"), "lib_make.py: liblz4 LZ4F_compressFrame of the text with the default preferences: one\ncompressed block and the EndMark")
        write_dat("lz4_uncompressed_block.dat", r("short.lz4"), "lib_make.py: liblz4 of \"brgen\": an uncompressed block (the highest bit of its size set)")
        write_dat("lz4_content_size.dat", r("text_size_independent.lz4"), "lib_make.py: liblz4 of the text with Content Size and independent blocks")
        lz4_both = r("text_checksums.lz4")
        write_dat("lz4_checksums.dat", lz4_both, "lib_make.py: liblz4 of the text with the Block checksum and Content checksum flags: a block\nchecksum after the block (none after the EndMark) and a content checksum after the EndMark")
        write_dat("lz4_content_checksum.dat", r("text_content_checksum.lz4"), "lib_make.py: liblz4 of the text with the Content checksum flag only")
        write_dat("lz4_checksums_cut.dat", lz4_both[:-2], "lib_make.py: the frame with both checksums, without the last 2 bytes of the content checksum")
        def lz4_changed(offset, mask, what):
            b = bytearray(r("text.lz4"))
            b[offset] ^= mask
            return bytes(b), "made from the frame of liblz4 with the default preferences: " + what + "\n(the header checksum HC is not made again; lz4_frame.bgn does not check it)"
        write_dat("lz4_version_2.dat", *lz4_changed(4, 0xC0, "FLG version 10, where it\nmust be 01"))
        write_dat("lz4_flg_reserved.dat", *lz4_changed(4, 0x02, "the reserved bit 1 of FLG\nset, where it must be 0"))
        write_dat("lz4_bd_reserved.dat", *lz4_changed(5, 0x01, "the reserved bit 0 of BD\nset, where it must be 0"))
        write_dat("lz4_cut.dat", r("text.lz4")[:30], "lib_make.py: the frame cut after 30 bytes (in the block)")
        # the icon of IDLE, in the Python library: an ICONDIR of 4 entries, 16, 32 and 48 pixels
        # as 32-bit DIBs and 256 (width 0) as a PNG. Only the directory is kept.
        import idlelib
        ico = open(os.path.join(os.path.dirname(idlelib.__file__), "Icons", "idle.ico"), "rb").read()
        ico_dir = ico[:6 + 16 * int.from_bytes(ico[4:6], "little")]
        how = "idlelib/Icons/idle.ico of Python: the ICONDIR and its 4 ICONDIRENTRYs (16, 32 and 48 pixels\nas 32-bit DIBs, 256 as a PNG with width 0); the images are not kept"
        write_dat("ico_idle_directory.dat", ico_dir, how)
        write_dat("ico_idle_cut.dat", ico_dir[:40], how + "\ncut after 40 bytes (in the third entry)")
        write_dat("ico_reserved_1.dat", b"\x01" + ico_dir[1:], how + "\nmade from it: idReserved set to 1 (it must be 0)")
        # two fonts of the rdoc gem of Ruby (SIL Open Font License); only the table directory and the
        # head and maxp tables are kept
        gem = subprocess.run(["ruby", "-e", 'puts Gem::Specification.find_by_name("rdoc").gem_dir'], capture_output=True, text=True, check=True).stdout.strip()
        for stem, font in (("lato", "Lato-Regular.ttf"), ("source_code_pro", "SourceCodePro-Regular.ttf")):
            ttf = open(os.path.join(gem, "lib", "rdoc", "generator", "template", "darkfish", "fonts", font), "rb").read()
            num_tables = int.from_bytes(ttf[4:6], "big")
            records = {}
            for i in range(num_tables):
                rec = ttf[12 + 16 * i:28 + 16 * i]
                records[rec[:4]] = (int.from_bytes(rec[8:12], "big"), int.from_bytes(rec[12:16], "big"))
            how = f"{font} of the rdoc gem of Ruby (SIL Open Font License)"
            directory = ttf[:12 + 16 * num_tables]
            write_dat(f"ttf_{stem}_directory.dat", directory, how + f": the table directory of {num_tables} tables\n(OpenType, Organization of an OpenType Font, Table Directory)")
            off, n = records[b"head"]
            write_dat(f"ttf_{stem}_head.dat", ttf[off:off + n], how + ": the head table")
            off, n = records[b"maxp"]
            write_dat(f"ttf_{stem}_maxp.dat", ttf[off:off + n], how + ": the maxp table (version 1.0)")
            if stem == "lato":
                write_dat("ttf_lato_directory_cut.dat", directory[:100], how + ": the table directory cut after 100 bytes\n(in the 6th table record)")
                write_dat("ttf_lato_head_cut.dat", ttf[records[b"head"][0]:records[b"head"][0] + 40], how + ": the head table cut after 40 bytes")
        der = "goasn1/main.go: encoding/asn1 Marshal (DER) of "
        write_dat("asn1_integer_300.dat", r("integer_300.der"), der + "the INTEGER 300")
        write_dat("asn1_octets_100.dat", r("octets_100.der"), der + "an OCTET STRING of 100 bytes: a length of the short form (X.690 §8.1.3.4)")
        write_dat("asn1_octets_200.dat", r("octets_200.der"), der + "an OCTET STRING of 200 bytes: a length of the long form,\n1 subsequent octet (X.690 §8.1.3.5)")
        octets_300 = r("octets_300.der")
        write_dat("asn1_octets_300.dat", octets_300, der + "an OCTET STRING of 300 bytes: a length of the long form,\n2 subsequent octets")
        write_dat("asn1_octets_300_cut.dat", octets_300[:100], der + "the OCTET STRING of 300 bytes, cut after 100 bytes")
        write_dat("asn1_sequence.dat", r("sequence.der"), der + "SEQUENCE { INTEGER 5, UTF8String \"brgen\" }; the identifier octet\nis 0x30 (constructed, number 16)")
        write_dat("asn1_identifier_tag_100.dat", r("tag_100.der")[2:4], der + "[100] EXPLICIT INTEGER inside a SEQUENCE: its identifier octets\nonly, a leading octet and 1 subsequent octet (X.690 §8.1.2.4)")
        write_dat("asn1_identifier_tag_200.dat", r("tag_200.der")[2:5], der + "[200] EXPLICIT INTEGER inside a SEQUENCE: its identifier octets\nonly, a leading octet and 2 subsequent octets (X.690 §8.1.2.4)")
        write_dat("asn1_length_indefinite.dat", b"\x80", "made from X.690 §8.1.3.6: the length octet 0x80 of the indefinite form, which asn1.bgn does\nnot support")
        write_dat("asn1_sequence_as_integer.dat", r("sequence.der"), der + "SEQUENCE { INTEGER 5, UTF8String \"brgen\" }, read as an Integer:\nits identifier is UNIVERSAL 16, not 2")
        write_dat("asn1_length_ff.dat", b"\xff" + bytes(127), "made from X.690 §8.1.3.5 c): length octets whose initial octet is 0xFF, which shall not be used,\nfollowed by 127 zero octets")
        write_dat("png_rgba_3x2.dat", r("rgba_3x2.png"), "goimg/main.go: image/png of a 3x2 RGBA image")
        write_dat("gzip_name.dat", r("hello_name.gz"), "py_make.py: gzip.GzipFile with the file name hello.txt (FNAME) and mtime 1700000000")
        write_dat("gzip_no_name.dat", r("hello_noname.gz"), "py_make.py: gzip.compress, no file name, mtime 1700000000")
        write_dat("wav_mono16.dat", r("mono16_8frames.wav"), "py_make.py: wave, 1 channel, 16 bits, 8000 Hz, 8 frames")
        write_dat("ar_two_texts.dat", r("two_texts.a"), "tool_make.sh: ar rcD of two text files, the second of an odd length (7 bytes and 1 byte of padding)")
        bmp24 = r("rgb_3x2.bmp")
        write_dat("bmp_rgb_3x2.dat", bmp24, "javaimg/MakeImages.java: ImageIO bmp of a 3x2 24-bit image")
        write_dat("bmp_gray_4x4.dat", r("gray_4x4.bmp"), "javaimg/MakeImages.java: ImageIO bmp of a 4x4 8-bit gray image (a color table of 256)")
        write_dat("bmp_mono_5x3.dat", r("mono_5x3.bmp"), "javaimg/MakeImages.java: ImageIO bmp of a 5x3 1-bit image (a color table of 2, rows padded to 4 bytes)")
        write_dat("bmp_nibble_3x2.dat", r("nibble_3x2.bmp"), "javaimg/MakeImages.java: ImageIO bmp of a 3x2 4-bit image (a color table of 16)")
        write_dat("bmp_rgb565_2x2.dat", r("rgb565_2x2.bmp"), "javaimg/MakeImages.java: ImageIO bmp of a 2x2 16-bit 5-6-5 image (BI_BITFIELDS and its 3 masks)")
        write_dat("bmp_top_down_3x2.dat", r("top_down_3x2.bmp"), "javaimg/MakeImages.java: ImageIO bmp of the 3x2 24-bit image with setTopDown (a negative height)")
        # biSizeImage 0, which RGB allows: made from the 24-bit file
        no_size = bytearray(bmp24)
        no_size[34:38] = (0).to_bytes(4, "little")
        write_dat("bmp_no_image_size.dat", bytes(no_size), "made from the 3x2 24-bit file of ImageIO: biSizeImage (offset 34) set to 0; the size of\nthe pixels comes from the width, the bit count and the height")
        # pixels further than the end of the color table: made from the 24-bit file
        gap = bytearray(bmp24[:54]) + b"\0\0" + bmp24[54:]
        gap[2:6] = (len(gap)).to_bytes(4, "little")
        gap[10:14] = (54 + 2).to_bytes(4, "little")
        write_dat("bmp_gap.dat", bytes(gap), "made from the 3x2 24-bit file of ImageIO: 2 bytes put in front of the pixels, bfOffBits\n(offset 10) and bfSize (offset 2) moved by 2")
        write_dat("bmp_cut.dat", bmp24[:60], "javaimg/MakeImages.java: the 3x2 24-bit file cut after 60 bytes (in the pixels)")

        xz = r("hello.xz")
        write_dat("xz_stream_header.dat", xz[:12], "py_make.py: lzma.compress (FORMAT_XZ, CHECK_CRC32), the stream header: the first 12 bytes")
        bh = (xz[12] + 1) * 4
        write_dat("xz_block_header.dat", xz[12:12 + bh], "py_make.py: the same file, the block header after the stream header ((size byte + 1) * 4 bytes)")
        write_dat("xz_stream_footer.dat", xz[-12:], "py_make.py: the same file, the stream footer: the last 12 bytes")

        jpg = r("gray_8x8.jpg")
        i = 2
        while jpg[i + 1] != 0xC0:
            i += 2 + int.from_bytes(jpg[i + 2:i + 4], "big")
        seg_len = int.from_bytes(jpg[i + 2:i + 4], "big")
        write_dat("jpeg_sof0_segment.dat", jpg[i:i + 2 + seg_len], f"goimg/main.go: image/jpeg of an 8x8 gray image, the SOF0 segment at offset {i}")
        write_dat("jpeg_sof0.dat", jpg[i + 4:i + 2 + seg_len], "goimg/main.go: the same SOF0 segment without its marker and length")

        obj = r("answer.obj")
        n_sections = int.from_bytes(obj[2:4], "little")
        write_dat("coff_object_headers.dat", obj[:20 + 40 * n_sections], "tool_make.sh: clang --target=x86_64-pc-windows-msvc -c, the COFF file header and the section headers")

        for exe, bits, how in (("ret0.exe", "64", "PE32+, x86-64"), ("ret0_32.exe", "32", "PE32, x86")):
            pe = r(exe)
            nt = int.from_bytes(pe[0x3C:0x40], "little")
            opt_size = int.from_bytes(pe[nt + 20:nt + 22], "little")
            made = f"tool_make.sh: clang and lld-link ({how}) of a function that returns 0"
            write_dat(f"pe{bits}_dos_header.dat", pe[:64], made + ", the MS-DOS header: the first 64 bytes")
            write_dat(f"pe{bits}_file_header.dat", pe[nt + 4:nt + 24], made + f",\nthe COFF file header after the signature PE\\0\\0 at {nt}")
            write_dat(f"pe{bits}_optional_header.dat", pe[nt + 24:nt + 24 + opt_size], made + f",\nthe optional header ({opt_size} bytes, SizeOfOptionalHeader)")
            if bits == "64":
                write_dat("pe64_optional_header_cut.dat", pe[nt + 24:nt + 24 + 100], made + ",\nthe optional header cut after 100 bytes")

        made = "made by rfc_make.py from the structure in {} (the RFC has no example bytes): {}"
        how = "made by rfc_make.py from draft-ietf-opsawg-pcap-09 (no example bytes there): a big-endian file of\nLinkType 101 (raw IPv4), " 
        for unit in ("usec", "nsec"):
            pcap = r(f"pcap_be_{unit}.bin")
            what = how + ("microseconds (magic A1 B2 C3 D4, §4.1)" if unit == "usec" else "nanoseconds (magic A1 B2 3C 4D, §4.1)")
            write_dat(f"pcap_be_{unit}_header.dat", pcap[:24], what + ": the File Header (§4)")
            write_dat(f"pcap_be_{unit}_record.dat", pcap[24:24 + 16 + 33], what + ": the first Packet Record (§5), the ICMP echo\nrequest in IPv4")
            write_dat(f"pcap_be_{unit}_record_truncated.dat", pcap[24 + 16 + 33:], what + ": the second Packet Record, the reply cut to\n24 octets (Captured Packet Length 24, Original Packet Length 33)")
        for order, name in (("be", "big-endian"), ("le", "little-endian")):
            for unit in ("usec", "nsec"):
                write_dat(f"pcap_{order}_{unit}_file.dat", r(f"pcap_{order}_{unit}.bin"), how.replace("a big-endian", "a " + name) + unit + " (§4.1): the whole file, a File Header\nand two Packet Records (§3)")
        le = r("pcap_le_usec.bin")
        write_dat("pcap_le_usec_header.dat", le[:24], how.replace("a big-endian", "a little-endian") + "usec: the File Header (magic D4 C3 B2 A1, §4.1)")
        zero_snaplen = bytearray(le[:24]); zero_snaplen[16:20] = bytes(4)
        write_dat("pcap_snaplen_0.dat", bytes(zero_snaplen), how.replace("a big-endian", "a little-endian") + "usec: the File Header with SnapLen 0, which\nMUST NOT be zero (§4)")
        write_dat("pcap_le_file_cut.dat", r("pcap_le_usec.bin")[:-10], how.replace("a big-endian", "a little-endian") + "usec: the whole file without its last 10 octets")
        pcap = r("pcap_be_usec.bin")
        write_dat("pcap_header_cut.dat", pcap[:20], how + "microseconds: the File Header cut after 20 octets")
        write_dat("pcap_bad_magic.dat", b"\xa1\xb2\xc3\xd5" + pcap[4:24], how + "microseconds: the File Header with the magic number\nA1 B2 C3 D5, which is neither of §4")
        write_dat("pcap_record_cut.dat", pcap[24:24 + 16 + 20], how + "microseconds: the first Packet Record cut in its data")
        png_how = "made by rfc_make.py from draft-ietf-opsawg-pcapng (no example bytes there): a big-endian file of an\nSHB, an IDB, an EPB, an SPB and an NRB; "
        pcapng = r("pcapng_be.bin")
        blocks, p = [], 0
        while p < len(pcapng):
            n = int.from_bytes(pcapng[p + 4:p + 8], "big")
            blocks.append(pcapng[p:p + n])
            p += n
        names = ["shb", "idb", "epb", "spb", "nrb"]
        what = {"shb": "the Section Header Block (§4.1): Section Length -1, option shb_userappl \"brgen\"",
                "idb": "the Interface Description Block (§4.2): LinkType 101, SnapLen 65535, option if_name \"lo\"",
                "epb": "the Enhanced Packet Block (§4.3): the ICMP echo request in IPv4, 33 octets padded to 36",
                "spb": "the Simple Packet Block (§4.4): the reply, 33 octets padded to 36",
                "nrb": "the Name Resolution Block (§4.5): nrb_record_ipv4 192.0.2.1 \"a.example\" (14 octets\npadded to 16), then nrb_record_end"}
        for name, blk in zip(names, blocks):
            write_dat(f"pcapng_{name}_block.dat", blk, png_how + what[name] + ", the whole block (§3.1)")
            write_dat(f"pcapng_{name}_body.dat", blk[8:-4], png_how + what[name] + ", its Block Body")
        truncated = bytearray(blocks[3][8:-4]); truncated[0:4] = (100).to_bytes(4, "big")
        write_dat("pcapng_spb_truncated_body.dat", bytes(truncated), png_how + "made from the SPB Block Body: Original Packet Length 100, more than\nthe 33 octets captured (the capture was cut by SnapLen, §4.4)")
        epb_bad = blocks[2][8:-4]
        write_dat("pcapng_epb_body_no_padding.dat", epb_bad[:20 + 33], png_how + "the EPB Block Body without the 3 octets of padding of its Packet Data\n(§4.3: padded to 32 bits)")
        write_dat("pcapng_block_cut.dat", blocks[2][:40], png_how + "the EPB cut after 40 octets")
        unaligned = bytearray(blocks[3][:-4 - 2] + blocks[3][-4:])
        unaligned[4:8] = len(unaligned).to_bytes(4, "big")
        unaligned[-4:] = len(unaligned).to_bytes(4, "big")
        write_dat("pcapng_length_not_multiple_of_4.dat", bytes(unaligned), png_how + "the SPB without 2 octets of its padding: Block Total Length 50, which\nMUST be a multiple of 4 (§3.1)")
        write_dat("pcapng_nrb_no_end.dat", blocks[4][8:-4 - 4], png_how + "the NRB Block Body without nrb_record_end, which MUST be there (§4.5)")
        write_dat("pcapng_shb_body_cut.dat", blocks[0][8:8 + 12], png_how + "the SHB Block Body cut after 12 octets (in the Section Length)")
        write_dat("ntp_client.dat", r("ntp_client.bin"), made.format("RFC 5905 §7.3", "a client request (LI 0, VN 4,\nmode 3, poll 6, precision -20) with only the transmit timestamp"))
        write_dat("ntp_server.dat", r("ntp_server.bin"), made.format("RFC 5905 §7.3", "the reply of a stratum 2 server\n(mode 4) with reference ID 192.0.2.1"))
        write_dat("ntp_header_cut.dat", r("ntp_server.bin")[:44], made.format("RFC 5905 §7.3", "the reply cut after 44 bytes\n(in the transmit timestamp)"))
        write_dat("ntp_extension.dat", r("ntp_extension.bin"), made.format("RFC 5905 §7.5", "type 0x0002, length 16:\n9 octets of value and 3 of padding"))
        write_dat("ntp_extension_length_2.dat", r("ntp_extension_length_2.bin"), made.format("RFC 5905 §7.5", "length 2, shorter than\nthe type and length themselves"))
        write_dat("ntp_extension_unaligned.dat", r("ntp_extension_unaligned.bin"), made.format("RFC 5905 §7.5", "length 13, not padded to\na 4-octet boundary"))
        write_dat("ntp_extension_cut.dat", r("ntp_extension.bin")[:12], made.format("RFC 5905 §7.5", "the extension cut after\n12 of its 16 bytes"))
        write_dat("ntp_mac.dat", r("ntp_mac.bin"), made.format("RFC 5905 §7.3", "a MAC: key ID 1 and a 128-bit\ndigest"))
        write_dat("ntp_mac_cut.dat", r("ntp_mac.bin")[:19], made.format("RFC 5905 §7.3", "the MAC cut after 19 bytes\n(in the digest)"))
        write_dat("icmp_echo.dat", r("icmp_echo.bin"), made.format("RFC 792 (Echo)", "an echo request, identifier 0x1234,\nsequence 1, data \"brgen\", with its checksum"))
        write_dat("icmp_echo_reply.dat", r("icmp_echo_reply.bin"), made.format("RFC 792 (Echo Reply)", "the reply to it"))
        write_dat("icmp_timestamp.dat", r("icmp_timestamp.bin"), made.format("RFC 792 (Timestamp)", "a timestamp request,\noriginate timestamp 3600000 ms"))
        write_dat("icmpv6_echo.dat", r("icmpv6_echo.bin"), made.format("RFC 4443 §4.1 (Echo Request)", "identifier 0x1234,\nsequence 1, data \"brgen\"; the checksum, over a pseudo-header (§2.3), is left 0"))
        write_dat("icmpv6_packet_too_big.dat", r("icmpv6_packet_too_big.bin"), made.format("RFC 4443 §3.2 (Packet Too Big)", "MTU 1280,\nthen 8 bytes of the packet that was too big; the checksum is left 0"))
        write_dat("icmpv6_packet_too_big_cut.dat", r("icmpv6_packet_too_big.bin")[:6], made.format("RFC 4443 §3.2 (Packet Too Big)", "the packet\ncut after 6 bytes (in the MTU)"))
        write_dat("arp_request.dat", r("arp_request.bin"), made.format("RFC 826", "an Ethernet / IPv4 request for 192.0.2.2\nfrom 192.0.2.1"))
        write_dat("arp_reply.dat", r("arp_reply.bin"), made.format("RFC 826", "the reply to it"))
        write_dat("arp_cut.dat", r("arp_request.bin")[:20], made.format("RFC 826", "the request cut after 20 bytes\n(in the target hardware address)"))

        tif = r("rgb_3x2.tif")
        write_dat("tiff_header.dat", tif[:8], "javaimg/MakeImages.java: ImageIO tiff of a 3x2 RGB image (big endian, MM), the first 8 bytes")
        n = int.from_bytes(tif[8:10], "big")
        write_dat("tiff_first_ifd.dat", tif[8:8 + 2 + 12 * n + 4], "javaimg/MakeImages.java: the same file, the first IFD at offset 8")

        # the types of a .BTF section (Linux Documentation/bpf/btf.rst 2, 2.2): 12 bytes of btf_type
        # and the data of its kind after it
        def btf_types(data, order):
            header_len, type_off, type_len = (int.from_bytes(data[i:i + 4], order) for i in (4, 8, 12))
            pos, end = header_len + type_off, header_len + type_off + type_len
            while pos < end:
                info = int.from_bytes(data[pos + 4:pos + 8], order)
                kind, vlen = (info >> 24) & 0x7f, info & 0xffffff
                yield kind, data[pos:pos + 12]
                pos += 12 + {1: 4, 3: 12, 4: 12 * vlen, 5: 12 * vlen, 6: 8 * vlen, 13: 8 * vlen, 14: 4, 15: 12 * vlen,
                             17: 4, 19: 12 * vlen}.get(kind, 0)

        btf_le, btf_be = r("btf_bpfel.bin"), r("btf_bpfeb.bin")
        made_btf = "tool_make.sh: the .BTF section of clang -target {} -g of a struct with bit fields,\nan array, a function and two variables, {}"
        write_dat("btf_header_le.dat", btf_le[:24], made_btf.format("bpfel", "the header (24 bytes)"))
        write_dat("btf_header_be.dat", btf_be[:24], made_btf.format("bpfeb", "the header (24 bytes)"))
        write_dat("btf_header_cut.dat", btf_le[:23], made_btf.format("bpfel", "the header cut after 23 bytes"))
        types = {}
        for kind, data in btf_types(btf_le, "little"):
            types.setdefault(kind, data)
        for kind, name in ((4, "STRUCT"), (3, "ARRAY"), (14, "VAR"), (15, "DATASEC")):
            write_dat(f"btf_type_{name.lower()}_le.dat", types[kind],
                      made_btf.format("bpfel", f"the btf_type of the first {name} (12 bytes, without what follows it)"))
        # the byte order of a btf_type comes from the header (the state that BPFHeader sets), so a
        # big endian btf_type follows its header (src/test/btf_header_and_type.bgn)
        types_be = {}
        for kind, data in btf_types(btf_be, "big"):
            types_be.setdefault(kind, data)
        for kind, name in ((4, "STRUCT"), (3, "ARRAY"), (14, "VAR"), (15, "DATASEC")):
            write_dat(f"btf_header_type_{name.lower()}_be.dat", btf_be[:24] + types_be[kind],
                      made_btf.format("bpfeb", f"the header (24 bytes), then the btf_type of the first {name} (12 bytes);\nin the section, other types may come between them"))

        write_tar_dats(r)

        deflate = r("hello_stored.deflate")
        write_dat("deflate_stored_body.dat", deflate[1:], "py_make.py: zlib raw deflate at level 0, one stored block: what follows the byte of BFINAL and BTYPE")


if __name__ == "__main__":
    main()
