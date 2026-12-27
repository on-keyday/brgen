#!/bin/bash
# Writes one tar archive of the same text file with each writer here.
# usage: bash tar_make.sh <out dir>
set -e
out=$(realpath "$1"); t=$(mktemp -d); cd "$t"
printf 'hello, brgen\n' > hello.txt; chmod 644 hello.txt; touch -d @1700000000 hello.txt
gnu="tar --owner=root:0 --group=root:0"
$gnu --format=ustar -cf "$out/gnu_ustar.tar" hello.txt
# with an extended header of its own, because of the fraction of the time
touch -d @1700000000.5 hello.txt
$gnu --format=pax --pax-option=exthdr.name=PaxHeaders/%f,delete=atime,delete=ctime -cf "$out/gnu_pax.tar" hello.txt
touch -d @1700000000 hello.txt
$gnu --format=gnu -cf "$out/gnu_gnu.tar" hello.txt
$gnu --format=v7 -cf "$out/gnu_v7.tar" hello.txt
python3 -I - "$out" <<'P'
import sys, tarfile
def owner(i): i.uid = i.gid = 0; i.uname = i.gname = "root"; return i
with tarfile.open(sys.argv[1] + "/python_ustar.tar", "w", format=tarfile.USTAR_FORMAT) as f: f.add("hello.txt", filter=owner)
big = tarfile.TarInfo("big"); big.size = 9 << 30  # 9 GiB, the header alone
open(sys.argv[1] + "/python_gnu_9gib.header", "wb").write(big.tobuf(tarfile.GNU_FORMAT))
P
# Archive::Tar writes the numbers with leading spaces
perl -MArchive::Tar -e 'my $t = Archive::Tar->new; $t->add_data("hello.txt", "hello, brgen\n", {mtime => 1700000000, uid => 0, gid => 0, uname => "root", gname => "root", mode => 0644}); $t->write($ARGV[0])' "$out/perl.tar"
# the tar package that npm holds ends the numbers with a space and a NUL
node -e 'const p = require("path"); const t = require(p.join(p.dirname(require("fs").realpathSync(process.argv[1])), "../node_modules/tar")); t.create({file: process.argv[2], sync: true, portable: true}, ["hello.txt"])' "$(command -v npm)" "$out/npm.tar"
rm -r "$t"
