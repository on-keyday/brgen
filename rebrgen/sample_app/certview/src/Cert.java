import java.math.BigInteger;
import java.time.Instant;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/** One certificate: the decoded value, and the questions that the rest of the program asks. */
final class Cert {
    /** extnValue of an extension: the contents of the OCTET STRING. */
    record Extension(String oid, boolean critical, byte[] value) {}

    record Attribute(String oid, X509.Any value) {}

    final byte[] der;
    final X509.CertificateContents contents;
    final X509.TbsCertificate tbs;
    final Instant notBefore;
    final Instant notAfter;
    final Map<String, Extension> extensions;

    private Cert(byte[] der, X509.Certificate decoded) throws CertException {
        this.der = der;
        contents = decoded.contents.value;
        tbs = contents.tbs.value;
        notBefore = Der.time(tbs.validity.value.not_before);
        notAfter = Der.time(tbs.validity.value.not_after);
        extensions = extensions();
    }

    static Cert decode(byte[] der) throws CertException {
        var decoded = Der.read(der, new X509.Certificate(), X509.Certificate::decode);
        // What is verified is made from the decoded value, so it must be what was read
        if (!java.util.Arrays.equals(der, Der.write(decoded::encode))) {
            throw new CertException("the certificate has another encoding than DER");
        }
        return new Cert(der, decoded);
    }

    private Map<String, Extension> extensions() throws CertException {
        var found = new LinkedHashMap<String, Extension>();
        int last = 0;
        for (var part : tbs.trailer) {
            if ((part.tag & 0x1f) <= last) {
                throw new CertException("the parts after subjectPublicKeyInfo are not in order");
            }
            last = part.tag & 0x1f;
            if (version() < (part.tag == 0xa3 ? 3 : 2)) {
                throw new CertException("extensions or unique identifiers in a certificate of version " + version());
            }
            if (part.extensions() == null) {
                continue;
            }
            var list = part.extensions().value.items;
            if (list.length == 0) {
                throw new CertException("the list of extensions is empty");
            }
            for (var item : list) {
                var e = item.value;
                var oid = Der.oid(e.id);
                var critical = e.critical();
                if (found.put(oid, new Extension(oid, critical != null && critical.value != 0, e.value.body)) != null) {
                    throw new CertException("two extensions " + Names.of(oid));
                }
            }
        }
        return found;
    }

    /** 1, 2 or 3. */
    int version() {
        return tbs.version() == null ? 1 : tbs.version().version + 1;
    }

    BigInteger serial() {
        return Der.integer(tbs.serial_number);
    }

    String signatureAlgorithm() {
        return Der.oid(contents.signature_algorithm.value.algorithm);
    }

    /** The whole value of the parameters of an algorithm, or null. */
    static byte[] parameters(X509.AlgorithmIdentifier algorithm) {
        return algorithm.parameters.length == 0 ? null : Der.write(algorithm.parameters[0]::encode);
    }

    /** What the issuer has signed. */
    byte[] signed() {
        return Der.write(contents.tbs::encode);
    }

    byte[] signature() throws CertException {
        var bits = contents.signature_value.bits;
        if (bits.unused != 0) {
            throw new CertException("the signature does not end at a whole byte");
        }
        return bits.data;
    }

    byte[] publicKey() {
        return Der.write(tbs.subject_public_key_info::encode);
    }

    static byte[] bytes(X509.Name name) {
        return Der.write(name::encode);
    }

    /** The relative names in the order of the certificate, each with its attributes. */
    static List<List<Attribute>> attributes(X509.Name name) {
        var rdns = new ArrayList<List<Attribute>>();
        for (var rdn : name.rdns.items) {
            var list = new ArrayList<Attribute>();
            for (var attribute : rdn.items) {
                list.add(new Attribute(Der.oid(attribute.value.type), attribute.value.value));
            }
            rdns.add(list);
        }
        return rdns;
    }

    /** For a person: `C = US, O = Example, CN = a + OU = b`. */
    static String text(X509.Name name) {
        var rdns = new ArrayList<String>();
        for (var rdn : attributes(name)) {
            var parts = new ArrayList<String>();
            for (var a : rdn) {
                var value = Der.string(a.value());
                parts.add(Names.attribute(a.oid()) + " = "
                        + (value == null ? "#" + Der.hex(Der.write(a.value()::encode)) : quoted(value)));
            }
            rdns.add(String.join(" + ", parts));
        }
        return rdns.isEmpty() ? "(empty)" : String.join(", ", rdns);
    }

    /** So that `O = "x, CN = y"` is not shown as two attributes. */
    private static String quoted(String value) {
        var text = Der.printable(value);
        return text.matches(".*[,+=\"#<>;\\\\].*") || !text.strip().equals(text)
                ? '"' + text.replace("\\", "\\\\").replace("\"", "\\\"") + '"' : text;
    }

    // ---- the extensions that verification needs. null: the certificate does not have it

    /** -1: not a CA. Integer.MAX_VALUE: a CA with no limit. Else the limit of pathLenConstraint. */
    int pathLength() throws CertException {
        var e = extensions.get("2.5.29.19");
        if (e == null) {
            return -1;
        }
        boolean ca = false;
        int limit = Integer.MAX_VALUE;
        int last = 0;
        for (var item : Der.read(e.value(), new X509.BasicConstraints(), X509.BasicConstraints::decode).items.items) {
            if (item.tag <= last) {
                throw new CertException("the parts of basicConstraints are not in order");
            }
            last = item.tag;
            if (item.ca() != null) {
                ca = item.ca().value != 0;
            } else {
                var value = Der.integer(item.path_len());
                if (value.signum() < 0) {
                    throw new CertException("pathLenConstraint is negative");
                }
                limit = value.min(BigInteger.valueOf(Integer.MAX_VALUE - 1)).intValue();
            }
        }
        return ca ? limit : -1;
    }

    /** The nine bits of 4.2.1.3, digitalSignature first. */
    boolean[] keyUsage() throws CertException {
        var e = extensions.get("2.5.29.15");
        if (e == null) {
            return null;
        }
        var bits = Der.read(e.value(), new X509.KeyUsage(), X509.KeyUsage::decode).usage.bits;
        var usage = new boolean[Math.max(9, bits.data.length * 8 - bits.unused)];
        for (int i = 0; i < bits.data.length * 8 - bits.unused; i++) {
            usage[i] = (bits.data[i / 8] >> (7 - i % 8) & 1) != 0;
        }
        return usage;
    }

    List<String> extendedKeyUsage() throws CertException {
        var e = extensions.get("2.5.29.37");
        if (e == null) {
            return null;
        }
        var purposes = new ArrayList<String>();
        for (var oid : Der.read(e.value(), new X509.ExtKeyUsage(), X509.ExtKeyUsage::decode).purposes.items) {
            purposes.add(Der.oid(oid));
        }
        return purposes;
    }

    X509.GeneralName[] alternativeNames(String oid) throws CertException {
        var e = extensions.get(oid);
        return e == null ? null : Der.read(e.value(), new X509.AlternativeName(), X509.AlternativeName::decode).names.items;
    }
}
