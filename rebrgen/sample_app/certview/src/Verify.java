import java.security.GeneralSecurityException;
import java.security.KeyFactory;
import java.security.PublicKey;
import java.security.Signature;
import java.security.spec.PSSParameterSpec;
import java.security.spec.X509EncodedKeySpec;
import java.time.Instant;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * RFC 5280 6.1, without what is listed here: revocation, policies and name constraints are not looked at.
 * A critical extension that is not understood (name constraints among them) is a failure.
 */
final class Verify {
    private Verify() {}

    /** The trusted certificate is the last of path. problems is empty if the path is good. */
    record Result(List<Cert> path, List<String> problems) {
        boolean ok() {
            return problems.isEmpty();
        }
    }

    private static final int LONGEST = 10;

    private static final Map<String, String> SIGNATURES = Map.ofEntries(
            Map.entry("1.2.840.113549.1.1.5", "SHA1withRSA"),
            Map.entry("1.2.840.113549.1.1.11", "SHA256withRSA"),
            Map.entry("1.2.840.113549.1.1.12", "SHA384withRSA"),
            Map.entry("1.2.840.113549.1.1.13", "SHA512withRSA"),
            Map.entry("1.2.840.113549.1.1.10", "RSASSA-PSS"),
            Map.entry("2.16.840.1.101.3.4.3.2", "SHA256withDSA"),
            Map.entry("1.2.840.10045.4.1", "SHA1withECDSA"),
            Map.entry("1.2.840.10045.4.3.2", "SHA256withECDSA"),
            Map.entry("1.2.840.10045.4.3.3", "SHA384withECDSA"),
            Map.entry("1.2.840.10045.4.3.4", "SHA512withECDSA"),
            Map.entry("1.3.101.112", "Ed25519"), Map.entry("1.3.101.113", "Ed448"));

    /** SHA-1 (and MD5, which is not in SIGNATURES): two certificates with one signature can be made. */
    private static final Set<String> WEAK = Set.of("1.2.840.113549.1.1.5", "1.2.840.10045.4.1");

    private static final Map<String, String> KEYS = Map.of(
            "1.2.840.113549.1.1.1", "RSA", "1.2.840.113549.1.1.10", "RSASSA-PSS", "1.2.840.10040.4.1", "DSA",
            "1.2.840.10045.2.1", "EC", "1.3.101.112", "Ed25519", "1.3.101.113", "Ed448");

    private static final Set<String> UNDERSTOOD = Set.of("2.5.29.15", "2.5.29.19", "2.5.29.37", "2.5.29.17");

    static PublicKey key(Cert cert) throws CertException {
        var oid = Der.oid(cert.tbs.subject_public_key_info.value.algorithm.value.algorithm);
        var name = KEYS.get(oid);
        if (name == null) {
            throw new CertException("a key of an algorithm that is not known: " + Names.of(oid));
        }
        try {
            return KeyFactory.getInstance(name).generatePublic(new X509EncodedKeySpec(cert.publicKey()));
        } catch (GeneralSecurityException e) {
            throw new CertException("the public key: " + e.getMessage(), e);
        }
    }

    /** null if issuer has signed cert, else why not. */
    static String signatureProblem(Cert cert, Cert issuer) {
        var oid = cert.signatureAlgorithm();
        var name = SIGNATURES.get(oid);
        if (name == null) {
            return "a signature of an algorithm that is not known: " + Names.of(oid);
        }
        // 4.1.1.2: the algorithm is written twice, and only one of the two is signed
        if (!Arrays.equals(Der.write(cert.contents.signature_algorithm::encode), Der.write(cert.tbs.signature::encode))) {
            return "the two signature algorithms of the certificate differ";
        }
        try {
            var signature = Signature.getInstance(name);
            if (name.equals("RSASSA-PSS")) {
                var encoded = Cert.parameters(cert.contents.signature_algorithm.value);
                if (encoded == null) {
                    return "RSASSA-PSS without parameters";
                }
                var parameters = java.security.AlgorithmParameters.getInstance(name);
                parameters.init(encoded);
                signature.setParameter(parameters.getParameterSpec(PSSParameterSpec.class));
            }
            signature.initVerify(key(issuer));
            signature.update(cert.signed());
            return signature.verify(cert.signature()) ? null : "the signature is not of the key of the issuer";
        } catch (GeneralSecurityException | java.io.IOException | CertException e) {
            return "the signature cannot be checked: " + e.getMessage();
        }
    }

    /**
     * Looks for a path from leaf to one of trusted, through others. Of the ways that fail,
     * the one that came nearest to a trusted certificate is the result.
     */
    static Result verify(Cert leaf, List<Cert> others, List<Cert> trusted, Instant at) {
        var path = new ArrayList<Cert>();
        path.add(leaf);
        var self = find(trusted, leaf);
        if (self != null) {
            return new Result(path, problemsOfPath(path, at));
        }
        var best = search(path, others, trusted, at);
        return best != null ? best : new Result(path, withEnd(path, at));
    }

    private static List<String> withEnd(List<Cert> path, Instant at) {
        var problems = new ArrayList<String>();
        var last = path.get(path.size() - 1);
        problems.add("no trusted certificate for the issuer " + Cert.text(last.tbs.issuer));
        problems.addAll(problemsOfPath(path, at));
        return problems;
    }

    private static Cert find(List<Cert> in, Cert cert) {
        for (var c : in) {
            if (Arrays.equals(c.der, cert.der)) {
                return c;
            }
        }
        return null;
    }

    /** null if nothing in others or trusted has the name of the issuer of the last of path. */
    private static Result search(ArrayList<Cert> path, List<Cert> others, List<Cert> trusted, Instant at) {
        if (path.size() >= LONGEST) {
            return null;
        }
        var issuer = Cert.bytes(path.get(path.size() - 1).tbs.issuer);
        Result best = null;
        for (var anchor : trusted) {
            if (!Arrays.equals(Cert.bytes(anchor.tbs.subject), issuer)) {
                continue;
            }
            path.add(anchor);
            var result = new Result(List.copyOf(path), problemsOfPath(path, at));
            path.remove(path.size() - 1);
            if (result.ok()) {
                return result;
            }
            best = better(best, result);
        }
        for (var other : others) {
            if (!Arrays.equals(Cert.bytes(other.tbs.subject), issuer) || find(path, other) != null) {
                continue;
            }
            // a wrong key with the right name: do not go on from it
            if (signatureProblem(path.get(path.size() - 1), other) != null && best != null) {
                continue;
            }
            path.add(other);
            var result = search(path, others, trusted, at);
            if (result == null) {
                result = new Result(List.copyOf(path), withEnd(path, at));
            }
            path.remove(path.size() - 1);
            if (result.ok()) {
                return result;
            }
            best = better(best, result);
        }
        return best;
    }

    private static Result better(Result a, Result b) {
        return a == null || b.problems().size() < a.problems().size() ? b : a;
    }

    /** path: the leaf first, the trusted one last. */
    private static List<String> problemsOfPath(List<Cert> path, Instant at) {
        var problems = new ArrayList<String>();
        int below = 0;   // the CA certificates between this one and the leaf that are not self-issued
        for (int i = 0; i < path.size(); i++) {
            var cert = path.get(i);
            var who = "certificate " + i + " (" + Cert.text(cert.tbs.subject) + "): ";
            if (at.isBefore(cert.notBefore)) {
                problems.add(who + "not valid before " + cert.notBefore);
            }
            if (at.isAfter(cert.notAfter)) {
                problems.add(who + "expired at " + cert.notAfter);
            }
            try {
                for (var e : cert.extensions.values()) {
                    if (e.critical() && !UNDERSTOOD.contains(e.oid())) {
                        problems.add(who + "the critical extension " + Names.of(e.oid()) + " is not supported");
                    }
                }
                if (i > 0) {
                    // a trusted certificate of version 1 cannot say that it is a CA
                    int limit = cert.version() < 3 && i == path.size() - 1 ? Integer.MAX_VALUE : cert.pathLength();
                    if (limit < 0) {
                        problems.add(who + "is not a CA");
                    } else if (below > limit) {
                        problems.add(who + "allows " + limit + " CA certificates below it, but there are " + below);
                    }
                    var usage = cert.keyUsage();
                    if (usage != null && !usage[5]) {
                        problems.add(who + "may not sign certificates (keyUsage)");
                    }
                    if (!Arrays.equals(Cert.bytes(cert.tbs.subject), Cert.bytes(cert.tbs.issuer))) {
                        below++;
                    }
                }
            } catch (CertException e) {
                problems.add(who + e.getMessage());
            }
            if (i + 1 < path.size()) {
                var problem = signatureProblem(cert, path.get(i + 1));
                if (problem != null) {
                    problems.add(who + problem);
                } else if (WEAK.contains(cert.signatureAlgorithm())) {
                    problems.add(who + "signed with " + Names.of(cert.signatureAlgorithm()) + ", which is not safe");
                }
            }
        }
        return problems;
    }
}
