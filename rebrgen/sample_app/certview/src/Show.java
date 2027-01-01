import java.net.InetAddress;
import java.net.UnknownHostException;
import java.nio.charset.StandardCharsets;
import java.time.Instant;
import java.time.ZoneOffset;
import java.time.format.DateTimeFormatter;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/** A certificate as text, like `openssl x509 -text`. */
final class Show {
    private static final DateTimeFormatter DATE =
            DateTimeFormatter.ofPattern("uuuu-MM-dd HH:mm:ss 'UTC'", Locale.ROOT).withZone(ZoneOffset.UTC);
    private static final String[] USAGES = {"digitalSignature", "nonRepudiation", "keyEncipherment", "dataEncipherment",
            "keyAgreement", "keyCertSign", "cRLSign", "encipherOnly", "decipherOnly"};

    private final StringBuilder out = new StringBuilder();

    private Show() {}

    static String text(Cert cert) {
        var show = new Show();
        show.certificate(cert);
        return show.out.toString();
    }

    static String date(Instant at) {
        return DATE.format(at);
    }

    private void line(int depth, String text) {
        out.append("    ".repeat(depth)).append(text).append('\n');
    }

    private void bytes(int depth, byte[] data) {
        for (int i = 0; i < data.length; i += 20) {
            var row = new StringBuilder();
            for (int j = i; j < Math.min(data.length, i + 20); j++) {
                row.append(String.format("%02x", data[j])).append(j + 1 < data.length ? ":" : "");
            }
            line(depth, row.toString());
        }
    }

    private void certificate(Cert cert) {
        var tbs = cert.tbs;
        line(0, "Certificate:");
        line(1, "Version: " + cert.version());
        line(1, "Serial number: " + cert.serial().toString(16) + " (" + cert.serial() + ")");
        line(1, "Signature algorithm: " + Names.of(cert.signatureAlgorithm()));
        line(1, "Issuer: " + Cert.text(tbs.issuer));
        line(1, "Validity:");
        line(2, "Not before: " + date(cert.notBefore));
        line(2, "Not after:  " + date(cert.notAfter));
        line(1, "Subject: " + Cert.text(tbs.subject));
        publicKey(cert);
        for (var part : tbs.trailer) {
            if (part.issuer_unique_id() != null) {
                line(1, "Issuer unique identifier: " + Der.hex(part.issuer_unique_id().body));
            } else if (part.subject_unique_id() != null) {
                line(1, "Subject unique identifier: " + Der.hex(part.subject_unique_id().body));
            }
        }
        if (!cert.extensions.isEmpty()) {
            line(1, "Extensions:");
            for (var e : cert.extensions.values()) {
                line(2, Names.of(e.oid()) + (e.critical() ? " (critical):" : ":"));
                int before = out.length();
                try {
                    extension(cert, e);
                } catch (CertException problem) {
                    out.setLength(before);
                    line(3, "cannot be read: " + Der.printable(problem.getMessage()));
                    bytes(3, e.value());
                }
            }
        }
        line(1, "Signature:");
        bytes(2, cert.contents.signature_value.bits.data);
    }

    private void publicKey(Cert cert) {
        var info = cert.tbs.subject_public_key_info.value;
        var algorithm = info.algorithm.value;
        var oid = Der.oid(algorithm.algorithm);
        var data = info.subject_public_key.bits.data;
        line(1, "Public key: " + Names.of(oid));
        try {
            if (oid.equals("1.2.840.113549.1.1.1")) {
                var key = Der.read(data, new X509.RsaPublicKeyFile(), X509.RsaPublicKeyFile::decode).key.value;
                var modulus = Der.integer(key.modulus.value);
                line(2, "Modulus (" + modulus.bitLength() + " bits):");
                bytes(3, key.modulus.value.body);
                line(2, "Exponent: " + Der.integer(key.exponent.value));
                return;
            }
            if (algorithm.parameters.length == 1 && algorithm.parameters[0].tag == 0x06) {
                line(2, "Curve: " + Names.of(Der.oid(algorithm.parameters[0].body)));
            }
        } catch (CertException e) {
            line(2, "cannot be read: " + Der.printable(e.getMessage()));
        }
        bytes(2, data);
    }

    private void extension(Cert cert, Cert.Extension e) throws CertException {
        var value = e.value();
        switch (e.oid()) {
            case "2.5.29.14" -> bytes(3, Der.read(value, new X509.KeyIdentifier(), X509.KeyIdentifier::decode).identifier.body);
            case "2.5.29.15" -> {
                var usage = cert.keyUsage();
                var names = new ArrayList<String>();
                for (int i = 0; i < usage.length; i++) {
                    if (usage[i]) {
                        names.add(i < USAGES.length ? USAGES[i] : "bit " + i);
                    }
                }
                line(3, String.join(", ", names));
            }
            case "2.5.29.17", "2.5.29.18" -> names(3, cert.alternativeNames(e.oid()));
            case "2.5.29.19" -> {
                int limit = cert.pathLength();
                line(3, limit < 0 ? "CA: no" : limit == Integer.MAX_VALUE ? "CA: yes" : "CA: yes, path length: " + limit);
            }
            case "2.5.29.31" -> {
                for (var point : Der.read(value, new X509.CrlDistributionPoints(), X509.CrlDistributionPoints::decode).points.items) {
                    for (var item : point.items) {
                        if (item.point() != null && item.point().value.full_name() != null) {
                            names(3, item.point().value.full_name().items);
                        } else if (item.point() != null) {
                            line(3, "relative to the issuer: " + Der.hex(item.point().value.name_relative_to_issuer().body));
                        } else if (item.reasons() != null) {
                            line(3, "reasons: " + Der.hex(item.reasons().body));
                        } else {
                            line(3, "issuer of the CRL:");
                            names(4, item.crl_issuer().items);
                        }
                    }
                }
            }
            case "2.5.29.32" -> {
                for (var policy : Der.read(value, new X509.CertificatePolicies(), X509.CertificatePolicies::decode).policies.items) {
                    line(3, Names.of(Der.oid(policy.value.id)));
                    for (var qualifier : policy.value.qualifiers) {
                        line(4, "qualifiers: " + Der.hex(qualifier.body));
                    }
                }
            }
            case "2.5.29.35" -> {
                for (var item : Der.read(value, new X509.AuthorityKeyIdentifier(), X509.AuthorityKeyIdentifier::decode).items.items) {
                    if (item.key_identifier() != null) {
                        bytes(3, item.key_identifier().body);
                    } else if (item.cert_issuer() != null) {
                        names(3, item.cert_issuer().items);
                    } else {
                        line(3, "serial number: " + Der.integer(item.cert_serial_number()).toString(16));
                    }
                }
            }
            case "2.5.29.37" -> line(3, String.join(", ", cert.extendedKeyUsage().stream().map(Names::of).toList()));
            case "1.3.6.1.5.5.7.1.1" -> {
                for (var access : Der.read(value, new X509.AuthorityInfoAccess(), X509.AuthorityInfoAccess::decode).descriptions.items) {
                    line(3, Names.of(Der.oid(access.value.method)) + " - " + name(access.value.location));
                }
            }
            default -> bytes(3, value);
        }
    }

    private void names(int depth, X509.GeneralName[] names) {
        for (var name : names) {
            line(depth, name(name));
        }
    }

    private static String ascii(X509.Opaque value) {
        return Der.printable(new String(value.body, StandardCharsets.ISO_8859_1));
    }

    static String name(X509.GeneralName name) {
        return switch (name.tag) {
            case 0x81 -> "email: " + ascii(name.rfc822_name());
            case 0x82 -> "DNS: " + ascii(name.dns_name());
            case 0x86 -> "URI: " + ascii(name.uniform_resource_identifier());
            case 0xa4 -> "directory: " + Cert.text(name.directory_name().value);
            case 0x87 -> "IP address: " + address(name.ip_address().body);
            case 0x88 -> "registered ID: " + Der.oid(name.registered_id().body);
            case 0xa0 -> "other name: " + Der.hex(name.other_name().body);
            case 0xa3 -> "X.400 address: " + Der.hex(name.x400_address().body);
            default -> "EDI party name: " + Der.hex(name.edi_party_name().body);
        };
    }

    private static String address(byte[] body) {
        try {
            return InetAddress.getByAddress(body).getHostAddress();
        } catch (UnknownHostException e) {   // neither 4 nor 16 bytes
            return Der.hex(body);
        }
    }

    static List<String> summary(Cert cert) {
        return List.of("subject: " + Cert.text(cert.tbs.subject), "issuer:  " + Cert.text(cert.tbs.issuer),
                "valid:   " + date(cert.notBefore) + " to " + date(cert.notAfter));
    }
}
