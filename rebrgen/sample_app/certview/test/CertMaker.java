import java.io.ByteArrayOutputStream;
import java.math.BigInteger;
import java.nio.charset.StandardCharsets;
import java.security.KeyPair;
import java.security.Signature;
import java.util.ArrayList;
import java.util.List;

/** Makes certificates, good and bad, so that the tests do not need files. */
final class CertMaker {
    static final byte[] SHA256_RSA = tlv(0x30, tlv(0x06, hex("2a864886f70d01010b")), tlv(0x05));
    static final byte[] SHA256_ECDSA = tlv(0x30, tlv(0x06, hex("2a8648ce3d040302")));

    String subject = "leaf", issuer = "root";
    String from = "260101000000Z", to = "360101000000Z";
    int version = 3;
    BigInteger serial = BigInteger.valueOf(1000);
    final List<byte[]> extensions = new ArrayList<>();
    KeyPair key, signer;
    byte[] innerAlgorithm;   // of tbsCertificate, if it is to be another one

    CertMaker(String subject, KeyPair key, String issuer, KeyPair signer) {
        this.subject = subject;
        this.key = key;
        this.issuer = issuer;
        this.signer = signer;
    }

    static byte[] hex(String text) {
        return java.util.HexFormat.of().parseHex(text);
    }

    static byte[] join(byte[]... parts) {
        var out = new ByteArrayOutputStream();
        for (var part : parts) {
            out.writeBytes(part);
        }
        return out.toByteArray();
    }

    /** The setter of body sets the length, too. */
    static byte[] tlv(int tag, byte[]... contents) {
        var value = new X509.Any();
        value.tag = tag;
        value.body(join(contents));
        return Der.write(value::encode);
    }

    static byte[] name(String cn) {
        return tlv(0x30, tlv(0x31, tlv(0x30, tlv(0x06, hex("550403")), tlv(0x0c, cn.getBytes(StandardCharsets.UTF_8)))));
    }

    CertMaker extension(String oid, boolean critical, byte[] value) {
        extensions.add(critical ? tlv(0x30, tlv(0x06, hex(oid)), tlv(0x01, hex("ff")), tlv(0x04, value))
                : tlv(0x30, tlv(0x06, hex(oid)), tlv(0x04, value)));
        return this;
    }

    CertMaker ca(int pathLength) {
        return extension("551d13", true, pathLength < 0 ? tlv(0x30, tlv(0x01, hex("ff")))
                : tlv(0x30, tlv(0x01, hex("ff")), tlv(0x02, BigInteger.valueOf(pathLength).toByteArray())));
    }

    CertMaker valid(String from, String to) {
        this.from = from;
        this.to = to;
        return this;
    }

    CertMaker version(int version) {
        this.version = version;
        return this;
    }

    CertMaker serial(BigInteger serial) {
        this.serial = serial;
        return this;
    }

    private static byte[] time(String text) {
        return tlv(text.length() == 13 ? 0x17 : 0x18, text.getBytes(StandardCharsets.US_ASCII));
    }

    byte[] make() throws Exception {
        boolean rsa = signer.getPrivate().getAlgorithm().equals("RSA");
        var algorithm = rsa ? SHA256_RSA : SHA256_ECDSA;
        var tbs = tlv(0x30,
                version == 1 ? new byte[0] : tlv(0xa0, tlv(0x02, new byte[] {(byte) (version - 1)})),
                tlv(0x02, serial.toByteArray()), innerAlgorithm == null ? algorithm : innerAlgorithm, name(issuer),
                tlv(0x30, time(from), time(to)), name(subject), key.getPublic().getEncoded(),
                extensions.isEmpty() ? new byte[0] : tlv(0xa3, tlv(0x30, extensions.toArray(byte[][]::new))));
        var signature = Signature.getInstance(rsa ? "SHA256withRSA" : "SHA256withECDSA");
        signature.initSign(signer.getPrivate());
        signature.update(tbs);
        return tlv(0x30, tbs, algorithm, tlv(0x03, new byte[1], signature.sign()));
    }

    Cert cert() throws Exception {
        return Cert.decode(make());
    }
}
