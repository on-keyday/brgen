import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.security.GeneralSecurityException;
import java.security.KeyStore;
import java.util.ArrayList;
import java.util.Base64;
import java.util.Collections;
import java.util.List;

/** Certificates from files: PEM (any number of them) or DER (one), and the key stores of Java. */
final class Files {
    private Files() {}

    private static final String BEGIN = "-----BEGIN CERTIFICATE-----";
    private static final String END = "-----END CERTIFICATE-----";

    static List<Cert> read(Path path) throws CertException, IOException {
        return parse(java.nio.file.Files.readAllBytes(path), path.toString());
    }

    static List<Cert> parse(byte[] bytes, String name) throws CertException {
        var found = new ArrayList<Cert>();
        if (bytes.length > 0 && bytes[0] == 0x30) {
            found.add(decode(bytes, name));
            return found;
        }
        var text = new String(bytes, StandardCharsets.ISO_8859_1);
        for (int at = text.indexOf(BEGIN); at >= 0; at = text.indexOf(BEGIN, at)) {
            int from = at + BEGIN.length();
            int to = text.indexOf(END, from);
            var label = name + " #" + (found.size() + 1);
            if (to < 0) {
                throw new CertException(label + ": no " + END);
            }
            byte[] der;
            try {
                der = Base64.getDecoder().decode(text.substring(from, to).replaceAll("[ \t\r\n]", ""));
            } catch (IllegalArgumentException e) {
                throw new CertException(label + ": " + e.getMessage(), e);
            }
            found.add(decode(der, label));
            at = to;
        }
        if (found.isEmpty()) {
            throw new CertException(name + ": neither a DER nor a PEM certificate");
        }
        return found;
    }

    private static Cert decode(byte[] der, String label) throws CertException {
        try {
            return Cert.decode(der);
        } catch (CertException e) {
            throw new CertException(label + ": " + e.getMessage(), e);
        }
    }

    /** The trusted certificates: of a PEM or DER file, or of a key store (JKS or PKCS #12). */
    static List<Cert> trusted(Path path, char[] password) throws CertException, IOException {
        var bytes = java.nio.file.Files.readAllBytes(path);
        if (new String(bytes, StandardCharsets.ISO_8859_1).contains(BEGIN)) {
            return parse(bytes, path.toString());
        }
        try {
            var store = KeyStore.getInstance(path.toFile(), password);
            var found = new ArrayList<Cert>();
            for (var alias : Collections.list(store.aliases())) {
                if (store.isCertificateEntry(alias)) {
                    found.add(decode(store.getCertificate(alias).getEncoded(), path + " " + alias));
                }
            }
            return found;
        } catch (java.security.KeyStoreException e) {
            return parse(bytes, path.toString());   // not a key store
        } catch (GeneralSecurityException e) {
            throw new CertException(path + ": " + e.getMessage(), e);
        }
    }

    static Path systemTrust() {
        return Path.of(System.getProperty("java.home"), "lib", "security", "cacerts");
    }
}
