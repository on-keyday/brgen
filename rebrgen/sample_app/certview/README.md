# certview

Reads X.509 certificates (PEM or DER), prints them, and checks a chain: the
signatures, the dates, and who may sign. All reading of the certificate is done by
the Java that `ebm2java` makes from `bgn/asn1_der.bgn` and `bgn/x509.bgn`.

## Build

Needs a JDK (21 or later), and `ebmgen`, `ebm2java` and `libs2j.so` in `rebrgen/tool`
(or in the directory of `EBM_TOOL_DIR`). There are no packages to install.

```sh
sh build.sh     # makes gen/X509.java and out/
sh ci.sh        # the build and all of the tests, about 15 seconds; also needs openssl
```

`ebmgen` must have the fix of `x :T(input = data)` in a generic format (branch
`fix/generic-field-argument`). Without it no certificate can be read.

## Use

```sh
./certview show cert.pem
./certview verify leaf.pem middle.pem
./certview verify --trust root.pem --at 2027-01-01T00:00:00Z chain.pem
```

`verify` checks the first certificate of the files. The others may be used on the way
to a trusted one, in any order. `--trust` is a PEM or DER file, or a key store of Java
(JKS or PKCS #12, with `--password`); without it, the `cacerts` of this Java.

The exit status is 0 if the certificate is good, 1 if it is not, and 2 if a file or an
argument cannot be used.

## What verify does not check

- revocation (CRL, OCSP) and the name of the host
- policies and name constraints. If one of them is critical, the chain is refused
- who a leaf may be used by (`extKeyUsage` is only shown)
- keys that are too short. A signature with SHA-1 is refused, and MD5 is not known

Names are compared as bytes, so two names that differ only in case or in the string
type are two names (RFC 5280, 7.1, allows more).

A file that is not strict DER is refused, also where other programs accept it: a length
that is not the shortest, an integer with a zero too many, unused bits that are not 0.
Only the order of a `SET OF` is not looked at.

## Files

| File | What it does |
|---|---|
| `bgn/asn1_der.bgn` | DER: the length, the simple types, and `Sequence[T]`, `SequenceOf[T]` and others for any contents |
| `bgn/x509.bgn` | the certificate and the contents of nine extensions |
| `src/Cert.java` | one certificate: the questions that the others ask |
| `src/Der.java` | from generated values to those of Java |
| `src/Files.java` | PEM, DER and key stores |
| `src/Verify.java` | the search for a path, and what must be true of it |
| `src/Show.java`, `src/Names.java`, `src/Certview.java` | the text, and the command line |
| `test/CertMaker.java` | makes good and bad certificates with the generated encoder |
| `test/Tests.java` | the tests: every field against `java.security.cert`, paths against `CertPathValidator`, 20,000 damaged certificates |
