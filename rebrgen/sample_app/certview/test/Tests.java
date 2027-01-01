import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.PrintStream;
import java.math.BigInteger;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.security.KeyPair;
import java.security.KeyPairGenerator;
import java.security.KeyStore;
import java.security.cert.CertPathValidator;
import java.security.cert.CertPathValidatorException;
import java.security.cert.CertificateFactory;
import java.security.cert.PKIXParameters;
import java.security.cert.TrustAnchor;
import java.security.cert.X509Certificate;
import java.time.Instant;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Base64;
import java.util.Collections;
import java.util.Date;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Random;
import java.util.Set;
import java.util.TreeSet;

/** All of the tests, without a framework: java -cp out Tests DIRECTORY (of ci.sh, with the files of keytool). */
public final class Tests {
    interface Body {
        void run() throws Exception;
    }

    private static int passed, failed;
    private static long compared;
    private static KeyPair root, middle, leaf, other;
    private static final Instant NOW = Instant.parse("2027-01-01T00:00:00Z");

    static void test(String name, Body body) {
        long start = System.nanoTime();
        try {
            body.run();
            passed++;
            System.out.printf("ok    %s (%d ms)%n", name, (System.nanoTime() - start) / 1_000_000);
        } catch (Throwable e) {
            failed++;
            System.out.printf("FAIL  %s%n", name);
            e.printStackTrace(System.out);
        }
    }

    static void same(String what, Object ours, Object theirs) {
        compared++;
        if (!Objects.deepEquals(ours, theirs)) {
            throw new AssertionError(what + ": " + show(ours) + ", but Java says " + show(theirs));
        }
    }

    static String show(Object o) {
        return o instanceof byte[] b ? Der.hex(b) : o instanceof boolean[] b ? Arrays.toString(b) : String.valueOf(o);
    }

    static void check(boolean good, String what) {
        if (!good) {
            throw new AssertionError(what);
        }
    }

    static X509Certificate java(byte[] der) throws Exception {
        return (X509Certificate) CertificateFactory.getInstance("X.509").generateCertificate(new ByteArrayInputStream(der));
    }

    public static void main(String[] args) throws Exception {
        root = pair("RSA", 2048);
        middle = pair("EC", 256);
        leaf = pair("EC", 384);
        other = pair("EC", 256);
        var made = Path.of(args[0]);
        test("every field, against java.security.cert: the cacerts of Java", () -> corpus(Files.systemTrust()));
        test("every field: certificates of keytool", () -> corpus(made.resolve("keytool.p12")));
        test("every field: certificates of openssl", () -> {
            for (var cert : Files.read(made.resolve("openssl.pem"))) {
                fields(cert.der);
            }
        });
        test("every field: certificates of CertMaker", () -> {
            fields(new CertMaker("v1", leaf, "root", root) .version(1).make());
            fields(new CertMaker("years of 4 digits", leaf, "root", root).valid("19490101000000Z", "20500101000000Z").make());
            fields(new CertMaker("\u65e5\u672c, x=\"y\"", leaf, "root", root).make());
            fields(new CertMaker("big", leaf, "root", root) .serial(BigInteger.ONE.shiftLeft(159)).make());
        });
        test("the chain of keytool", () -> keytoolChain(made));
        test("paths, against CertPathValidator", Tests::paths);
        test("paths: what only certview looks at", Tests::ownPaths);
        test("a value made by hand", Tests::byHand);
        test("DER only", Tests::derOnly);
        test("damaged certificates", Tests::damaged);
        test("files: PEM and DER", Tests::files);
        test("text", Tests::text);
        test("the command line", () -> commandLine(made));
        System.out.printf("%d passed, %d failed, %d values compared with Java%n", passed, failed, compared);
        System.exit(failed == 0 ? 0 : 1);
    }

    static KeyPair pair(String algorithm, int bits) throws Exception {
        var g = KeyPairGenerator.getInstance(algorithm);
        g.initialize(bits);
        return g.generateKeyPair();
    }

    // ---- every field

    static void corpus(Path path) throws Exception {
        var store = KeyStore.getInstance(path.toFile(), "changeit".toCharArray());
        int n = 0;
        for (var alias : Collections.list(store.aliases())) {
            try {
                fields(store.getCertificate(alias).getEncoded());
            } catch (Throwable e) {
                throw new AssertionError(alias, e);
            }
            n++;
        }
        check(n > 5, "only " + n + " certificates in " + path);
        System.out.println("      " + n + " certificates");
    }

    static void fields(byte[] der) throws Exception {
        var ours = Cert.decode(der);   // compares the bytes of decode and encode
        var theirs = java(der);
        same("version", ours.version(), theirs.getVersion());
        same("serial", ours.serial(), theirs.getSerialNumber());
        same("signature algorithm", ours.signatureAlgorithm(), theirs.getSigAlgOID());
        var parameters = Cert.parameters(ours.contents.signature_algorithm.value);
        // Java says null for the parameter NULL
        same("signature parameters", parameters != null && parameters[0] == 5 ? null : parameters, theirs.getSigAlgParams());
        same("issuer", Cert.bytes(ours.tbs.issuer), theirs.getIssuerX500Principal().getEncoded());
        same("subject", Cert.bytes(ours.tbs.subject), theirs.getSubjectX500Principal().getEncoded());
        same("issuer as text", rfc2253(ours.tbs.issuer), theirs.getIssuerX500Principal().getName());
        same("subject as text", rfc2253(ours.tbs.subject), theirs.getSubjectX500Principal().getName());
        same("not before", ours.notBefore, theirs.getNotBefore().toInstant());
        same("not after", ours.notAfter, theirs.getNotAfter().toInstant());
        same("signed bytes", ours.signed(), theirs.getTBSCertificate());
        same("signature", ours.signature(), theirs.getSignature());
        same("public key", ours.publicKey(), theirs.getPublicKey().getEncoded());
        same("decoded public key", Verify.key(ours), theirs.getPublicKey());
        boolean[] issuerId = null, subjectId = null;
        for (var part : ours.tbs.trailer) {
            issuerId = part.issuer_unique_id() != null ? bits(part.issuer_unique_id().body) : issuerId;
            subjectId = part.subject_unique_id() != null ? bits(part.subject_unique_id().body) : subjectId;
        }
        same("issuer unique id", issuerId, theirs.getIssuerUniqueID());
        same("subject unique id", subjectId, theirs.getSubjectUniqueID());
        same("path length", ours.pathLength(), theirs.getBasicConstraints());
        same("key usage", ours.keyUsage(), theirs.getKeyUsage());
        same("extended key usage", ours.extendedKeyUsage(), theirs.getExtendedKeyUsage());
        same("subject alternative names", names(ours.alternativeNames("2.5.29.17")), names(theirs.getSubjectAlternativeNames()));
        same("issuer alternative names", names(ours.alternativeNames("2.5.29.18")), names(theirs.getIssuerAlternativeNames()));
        same("critical extensions", oids(ours, true), set(theirs.getCriticalExtensionOIDs()));
        same("other extensions", oids(ours, false), set(theirs.getNonCriticalExtensionOIDs()));
        for (var e : ours.extensions.values()) {
            same("extension " + e.oid(), CertMaker.tlv(4, e.value()), theirs.getExtensionValue(e.oid()));
        }
        check(!Show.text(ours).contains("cannot be read"), Show.text(ours));
    }

    static boolean[] bits(byte[] body) {
        var out = new boolean[(body.length - 1) * 8 - body[0]];
        for (int i = 0; i < out.length; i++) {
            out[i] = (body[1 + i / 8] >> (7 - i % 8) & 1) != 0;
        }
        return out;
    }

    static Set<String> oids(Cert cert, boolean critical) {
        var out = new TreeSet<String>();
        cert.extensions.values().stream().filter(e -> e.critical() == critical).forEach(e -> out.add(e.oid()));
        return out;
    }

    static Set<String> set(Set<String> oids) {
        return oids == null ? new TreeSet<>() : new TreeSet<>(oids);
    }

    static List<String> names(java.util.Collection<List<?>> names) {
        return names == null ? null : names.stream().map(n -> n.get(0) + " " + show(n.get(1))).toList();
    }

    static List<String> names(X509.GeneralName[] names) throws Exception {
        if (names == null) {
            return null;
        }
        var out = new ArrayList<String>();
        for (var n : names) {
            int type = n.tag & 0x1f;
            out.add(type + " " + switch (type) {
                case 1 -> new String(n.rfc822_name().body, StandardCharsets.US_ASCII);
                case 2 -> new String(n.dns_name().body, StandardCharsets.US_ASCII);
                case 4 -> rfc2253(n.directory_name().value);
                case 6 -> new String(n.uniform_resource_identifier().body, StandardCharsets.US_ASCII);
                case 7 -> java.net.InetAddress.getByAddress(n.ip_address().body).getHostAddress();
                case 8 -> Der.oid(n.registered_id().body);
                default -> Der.hex(Der.write(n::encode));
            });
        }
        return out;
    }

    private static final Map<String, String> KEYWORDS = Map.of("2.5.4.3", "CN", "2.5.4.6", "C", "2.5.4.7", "L", "2.5.4.8", "ST",
            "2.5.4.10", "O", "2.5.4.11", "OU", "2.5.4.9", "STREET", "0.9.2342.19200300.100.1.25", "DC", "0.9.2342.19200300.100.1.1", "UID");

    /** RFC 2253 as X500Principal writes it. */
    static String rfc2253(X509.Name name) {
        var rdns = new ArrayList<String>();
        for (var rdn : Cert.attributes(name)) {
            var parts = new ArrayList<String>();
            for (var a : rdn) {
                var keyword = KEYWORDS.get(a.oid());
                var text = Set.of(0x0c, 0x13, 0x14, 0x16, 0x1e, 0x1c, 0x1b).contains(a.value().tag) ? Der.string(a.value()) : null;
                if (keyword == null || text == null) {
                    parts.add((keyword == null ? a.oid() : keyword) + "=#" + Der.hex(Der.write(a.value()::encode)));
                    continue;
                }
                text = text.replaceAll("([,+=\"\\\\<>;])", "\\\\$1").replaceAll("^([ #])", "\\\\$1").replaceAll(" $", "\\\\ ");
                parts.add(keyword + "=" + text);
            }
            rdns.add(0, String.join("+", parts));
        }
        return String.join(",", rdns);
    }

    // ---- paths

    static void keytoolChain(Path made) throws Exception {
        var store = KeyStore.getInstance(made.resolve("keytool.p12").toFile(), "changeit".toCharArray());
        var chain = new ArrayList<Cert>();
        for (var c : store.getCertificateChain("leaf")) {
            chain.add(Cert.decode(c.getEncoded()));
        }
        check(chain.size() == 3, "the chain has " + chain.size());
        var at = chain.get(0).notBefore.plusSeconds(3600);
        var trust = List.of(chain.get(2));
        agree("keytool", chain.get(0), List.of(chain.get(1)), trust, at, true);
        agree("keytool, expired", chain.get(0), List.of(chain.get(1)), trust, at.plusSeconds(86400L * 365 * 90), false);
    }

    /** certview and CertPathValidator say the same of the path, and it is what is expected. */
    static void agree(String name, Cert cert, List<Cert> others, List<Cert> trusted, Instant at, boolean good) throws Exception {
        var ours = Verify.verify(cert, others, trusted, at);
        check(ours.ok() == good, name + ": certview says " + ours.problems());
        var path = new ArrayList<X509Certificate>();
        path.add(java(cert.der));
        for (var c : others) {
            path.add(java(c.der));
        }
        var anchors = new java.util.HashSet<TrustAnchor>();
        for (var c : trusted) {
            anchors.add(new TrustAnchor(java(c.der), null));
        }
        var parameters = new PKIXParameters(anchors);
        parameters.setRevocationEnabled(false);
        parameters.setDate(Date.from(at));
        String problem = null;
        try {
            CertPathValidator.getInstance("PKIX").validate(CertificateFactory.getInstance("X.509").generateCertPath(path), parameters);
        } catch (CertPathValidatorException e) {
            problem = e.getMessage();
        }
        compared++;
        check((problem == null) == good, name + ": certview says " + ours.problems() + ", Java says " + problem);
    }

    static CertMaker rootMaker() {
        return new CertMaker("root", root, "root", root).ca(-1);
    }

    static CertMaker middleMaker() {
        return new CertMaker("middle", middle, "root", root);
    }

    static CertMaker leafMaker() {
        return new CertMaker("leaf", leaf, "middle", middle);
    }

    static void paths() throws Exception {
        var trust = List.of(rootMaker().cert());
        var ca = middleMaker().ca(0).cert();
        agree("good", leafMaker().cert(), List.of(ca), trust, NOW, true);
        agree("signed by the trusted one", new CertMaker("x", leaf, "root", root).cert(), List.of(), trust, NOW, true);
        agree("expired leaf", leafMaker().valid("250101000000Z", "260101000000Z").cert(), List.of(ca), trust, NOW, false);
        agree("leaf of the future", leafMaker().valid("280101000000Z", "360101000000Z").cert(), List.of(ca), trust, NOW, false);
        agree("expired CA", leafMaker().cert(), List.of(middleMaker().ca(0).valid("250101000000Z", "260101000000Z").cert()), trust, NOW, false);
        agree("the last second", leafMaker().valid("260101000000Z", "270101000000Z").cert(), List.of(ca), trust, NOW, true);
        agree("one second later", leafMaker().valid("260101000000Z", "261231235959Z").cert(), List.of(ca), trust, NOW, false);
        agree("no basicConstraints", leafMaker().cert(), List.of(middleMaker().cert()), trust, NOW, false);
        agree("cA is false", leafMaker().cert(), List.of(middleMaker().extension("551d13", true, CertMaker.tlv(0x30)).cert()), trust, NOW, false);
        agree("CA without keyCertSign", leafMaker().cert(), List.of(middleMaker().ca(0)
                .extension("551d0f", true, CertMaker.hex("03020780")).cert()), trust, NOW, false);
        agree("CA with keyCertSign", leafMaker().cert(), List.of(middleMaker().ca(0)
                .extension("551d0f", true, CertMaker.hex("03020204")).cert()), trust, NOW, true);
        agree("signed with another key", new CertMaker("leaf", leaf, "middle", other).cert(), List.of(ca), trust, NOW, false);
        agree("unknown critical extension", leafMaker().extension("2a0304", true, CertMaker.tlv(5)).cert(), List.of(ca), trust, NOW, false);
        agree("unknown extension", leafMaker().extension("2a0304", false, CertMaker.tlv(5)).cert(), List.of(ca), trust, NOW, true);
        var second = new CertMaker("second", other, "middle", middle).ca(-1).cert();
        var below = new CertMaker("leaf", leaf, "second", other).cert();
        agree("more CAs than pathLenConstraint", below, List.of(second, ca), trust, NOW, false);
        agree("as many CAs as pathLenConstraint", below, List.of(second, middleMaker().ca(1).cert()), trust, NOW, true);
        agree("no way to a trusted one", leafMaker().cert(), List.of(ca), List.of(new CertMaker("else", other, "else", other).ca(-1).cert()), NOW, false);
    }

    static void ownPaths() throws Exception {
        var trust = List.of(rootMaker().cert());
        var ca = middleMaker().ca(0).cert();
        // the order of the others does not matter, and a CA of the same name with another key is passed over
        var wrong = new CertMaker("middle", other, "root", root).ca(0).cert();
        for (var others : List.of(List.of(wrong, ca), List.of(ca, wrong))) {
            var result = Verify.verify(leafMaker().cert(), others, trust, NOW);
            check(result.ok(), "" + result.problems());
        }
        // a circle of two that sign each other ends
        var a = new CertMaker("a", middle, "b", other).ca(-1).cert();
        var b = new CertMaker("b", other, "a", middle).ca(-1).cert();
        var circle = Verify.verify(new CertMaker("leaf", leaf, "a", middle).cert(), List.of(a, b), trust, NOW);
        check(!circle.ok() && circle.problems().get(0).startsWith("no trusted certificate"), "" + circle.problems());
        // the two algorithms of a certificate differ
        var two = leafMaker();
        two.innerAlgorithm = CertMaker.SHA256_RSA;
        var result = Verify.verify(two.cert(), List.of(ca), trust, NOW);
        check(!result.ok() && result.problems().toString().contains("algorithms of the certificate differ"), "" + result.problems());
        // a bit of the signed part is another one
        var der = leafMaker().make();
        var text = new String(der, StandardCharsets.ISO_8859_1);
        der[text.indexOf("leaf")] ^= 1;
        result = Verify.verify(Cert.decode(der), List.of(ca), trust, NOW);
        check(!result.ok() && result.problems().toString().contains("not of the key of the issuer"), "" + result.problems());
    }

    // ---- the generated code

    static void byHand() throws Exception {
        // body(bytes) sets the length. Without it encode says that the length is another one: it does not set it
        var purpose = new X509.Oid();
        purpose.tag = 6;
        purpose.body(CertMaker.hex("2b06010505070301"));
        var usage = new X509.ExtKeyUsage();
        usage.purposes.tag = 0x30;
        usage.purposes.items = new X509.Oid[] {purpose};
        try {
            Der.write(usage::encode);
            throw new AssertionError("encode now sets the length: FINDINGS.md F1 is out of date");
        } catch (X509.BgnError e) {
            check(e.getMessage().contains("which the encode does not set"), e.getMessage());
        }
        usage.purposes.body(Der.write(purpose::encode));
        same("made by hand", Der.hex(Der.write(usage::encode)), "300a06082b06010505070301");
        for (long length : new long[] {0, 1, 0x7f, 0x80, 0xff, 0x100, 0xffff, 0x10000, 0x7fffffffL, 0xffffffffL, 1L << 56, -1L}) {
            var l = new X509.DerLength();
            l.len = length;
            var back = Der.read(Der.write(l::encode), new X509.DerLength(), X509.DerLength::decode);
            check(back.len == length, length + " became " + back.len);
        }
    }

    static String problem(byte[] bytes) {
        try {
            Cert.decode(bytes);
            return null;
        } catch (CertException e) {
            return e.getMessage();
        }
    }

    static void derOnly() throws Exception {
        var good = leafMaker().make();
        check(problem(good) == null, "good");
        // 30 82 xx xx -> 30 83 00 xx xx (the same length, longer) and 30 80 (no length)
        check(problem(CertMaker.join(CertMaker.hex("308300"), Arrays.copyOfRange(good, 2, good.length))) != null, "a longer length");
        check(problem(CertMaker.join(CertMaker.hex("3080"), Arrays.copyOfRange(good, 4, good.length), new byte[2])) != null, "no length");
        check(problem(Arrays.copyOf(good, good.length + 1)) != null, "a byte after the end");
        check(problem(CertMaker.hex("3088ffffffffffffffff")) != null, "a length of 2^64 - 1");
        check(problem(CertMaker.hex("30887fffffffffffffff")) != null, "a length of 2^63 - 1");
        check(problem(new byte[0]) != null, "nothing");
        for (var l : new String[] {"8000", "8101", "817f", "82007f", "820080", "89010000000000000000", "ff"}) {
            try {
                Der.read(CertMaker.hex(l), new X509.DerLength(), X509.DerLength::decode);
                throw new AssertionError("the length " + l + " was read");
            } catch (CertException expected) {
            }
        }
        for (var i : new String[] {"0200", "02020001", "0202ff80"}) {
            try {
                Der.read(CertMaker.hex(i), new X509.Integer(), X509.Integer::decode);
                throw new AssertionError("the integer " + i + " was read");
            } catch (CertException expected) {
            }
        }
        for (var b : new String[] {"030108", "030107", "03020701", "0300"}) {
            try {
                Der.read(CertMaker.hex(b), new X509.BitString(), X509.BitString::decode);
                throw new AssertionError("the bit string " + b + " was read");
            } catch (CertException expected) {
            }
        }
    }

    /** Each certificate that is not read is refused with a message of certview, and never with another exception. */
    static void damaged() throws Exception {
        var good = leafMaker().ca(0).extension("551d11", false, CertMaker.tlv(0x30, CertMaker.tlv(0x82, "a.example".getBytes()),
                CertMaker.tlv(0xa4, CertMaker.name("x")))).make();
        int refused = 0, read = 0;
        for (int length = 0; length < good.length; length++) {
            check(problem(Arrays.copyOf(good, length)) != null, "the first " + length + " bytes were read");
        }
        var random = new Random(1);
        for (int i = 0; i < 20_000; i++) {
            var bad = good.clone();
            for (int n = 1 + random.nextInt(3); n > 0; n--) {
                bad[random.nextInt(bad.length)] = (byte) random.nextInt(256);
            }
            Cert cert;
            try {
                cert = Cert.decode(bad);
            } catch (CertException e) {
                refused++;
                continue;
            }
            read++;
            check(Arrays.equals(cert.der, Der.write(new X509.Certificate() {{ contents = decoded(bad); }}::encode)), "other bytes");
            Show.text(cert);
            Verify.verify(cert, List.of(), List.of(cert), NOW);
            Verify.verify(cert, List.of(cert), List.of(), NOW);
        }
        System.out.println("      " + refused + " refused, " + read + " read");
        check(refused > 1000 && read > 1000, "the damage is not of both kinds");
    }

    private static X509.Sequence_CertificateContents decoded(byte[] der) {
        var c = new X509.Certificate();
        c.decode(new X509.BgnInput(der));
        return c.contents;
    }

    // ---- files, text and the command line

    static String pem(byte[] der) {
        return "-----BEGIN CERTIFICATE-----\n" + Base64.getMimeEncoder(64, new byte[] {'\n'}).encodeToString(der) + "\n-----END CERTIFICATE-----\n";
    }

    static String fileProblem(String text) {
        try {
            Files.parse(text.getBytes(StandardCharsets.ISO_8859_1), "x");
            return null;
        } catch (CertException e) {
            return e.getMessage();
        }
    }

    static void files() throws Exception {
        var a = leafMaker().make();
        var b = middleMaker().make();
        check(Files.parse(a, "x").size() == 1, "DER");
        var two = Files.parse(("some text\r\n" + pem(a).replace("\n", "\r\n") + "between\n" + pem(b)).getBytes(), "x");
        check(two.size() == 2 && Arrays.equals(two.get(0).der, a) && Arrays.equals(two.get(1).der, b), "two in a PEM");
        check(fileProblem("").contains("neither"), "nothing");
        check(fileProblem("-----BEGIN PRIVATE KEY-----").contains("neither"), "a key");
        check(fileProblem(pem(a).substring(0, 300)).contains("no -----END"), "cut");
        check(fileProblem(pem(a).replaceFirst("\nM", "\n*")) != null, "not base64");
        check(fileProblem(pem(a) + pem(b).replaceFirst("\nMI", "\nMA")).startsWith("x #2:"), "the second of two");
    }

    static void text() throws Exception {
        var cert = new CertMaker("a\u001b[2J\u202e, O = b", leaf, "", root).cert();
        var shown = Show.text(cert);
        check(shown.contains("Subject: CN = \"a\\\\u{1b}[2J\\\\u{202e}, O = b\""), shown);
        check(shown.chars().noneMatch(c -> c == 0x1b || c == 0x202e), "control characters");
        same("a large OID", Der.oid(CertMaker.hex("6983ffffffffffffffffff7f")), "2.25." + BigInteger.ONE.shiftLeft(72).subtract(BigInteger.ONE));
    }

    static void commandLine(Path made) throws Exception {
        var dir = java.nio.file.Files.createTempDirectory("certview");
        var chain = dir.resolve("chain.pem");
        var trust = dir.resolve("root.pem");
        var late = "2040-01-01T00:00:00Z";
        java.nio.file.Files.writeString(chain, pem(leafMaker().make()) + pem(middleMaker().ca(0).make()));
        java.nio.file.Files.writeString(trust, pem(rootMaker().make()));
        var out = new LinkedHashMap<String[], String>();
        out.put(new String[] {"0", "verify", "--at", "" + NOW, "--trust", "" + trust, "" + chain}, "OK at 2027-01-01");
        out.put(new String[] {"1", "verify", "--at", late, "--trust", "" + trust, "" + chain}, "expired at 2036");
        out.put(new String[] {"1", "verify", "--at", "" + NOW, "" + chain}, "no trusted certificate for the issuer CN = root");
        out.put(new String[] {"0", "show", "" + chain}, "basicConstraints (critical):\n            CA: yes, path length: 0");
        for (var e : out.entrySet()) {
            var bytes = new ByteArrayOutputStream();
            int code = Certview.run(Arrays.copyOfRange(e.getKey(), 1, e.getKey().length), new PrintStream(bytes, true, StandardCharsets.UTF_8));
            var text = bytes.toString(StandardCharsets.UTF_8);
            check(code == Integer.parseInt(e.getKey()[0]) && text.contains(e.getValue()), String.join(" ", e.getKey()) + "\n" + code + "\n" + text);
        }
        for (var bad : new String[][] {{"verify"}, {"show"}, {"what"}, {"verify", "--at"}, {"verify", "--at", "x", "" + chain}, {"verify", "--no"}}) {
            try {
                Certview.run(bad, System.out);
                throw new AssertionError(String.join(" ", bad) + " was accepted");
            } catch (CertException expected) {
            }
        }
        for (var f : new File(dir.toString()).listFiles()) {
            f.delete();
        }
        dir.toFile().delete();
    }
}
