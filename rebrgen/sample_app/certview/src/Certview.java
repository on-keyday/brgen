import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.time.Instant;
import java.time.format.DateTimeParseException;
import java.util.ArrayList;
import java.util.List;

/** The command line. */
public final class Certview {
    private static final String USAGE = """
            usage: certview show FILE...
                   certview verify [--trust FILE] [--password TEXT] [--at 2027-01-01T00:00:00Z] FILE...

            show     prints each certificate of the files (PEM or DER)
            verify   the first certificate of the files is checked; the others may be used on the way to a
                     trusted one. --trust: PEM, DER or a key store (default: the cacerts of this Java).
                     Revocation, policies, name constraints and the name of the host are not checked.
            exit     0: good, 1: the certificate is not good, 2: a file or an argument cannot be used""";

    public static void main(String[] args) {
        System.setOut(new java.io.PrintStream(new java.io.FileOutputStream(java.io.FileDescriptor.out), false, StandardCharsets.UTF_8));
        int code;
        try {
            code = run(args, System.out);
        } catch (CertException e) {
            System.err.println("certview: " + Der.printable(e.getMessage()));
            code = 2;
        } catch (IOException e) {
            System.err.println("certview: " + e);
            code = 2;
        }
        System.out.flush();
        System.exit(code);
    }

    static int run(String[] args, java.io.PrintStream out) throws CertException, IOException {
        if (args.length == 0) {
            out.println(USAGE);
            return 2;
        }
        return switch (args[0]) {
            case "show" -> show(args, out);
            case "verify" -> verify(args, out);
            case "-h", "--help" -> {
                out.println(USAGE);
                yield 0;
            }
            default -> throw new CertException("unknown command " + args[0]);
        };
    }

    private static int show(String[] args, java.io.PrintStream out) throws CertException, IOException {
        if (args.length < 2) {
            throw new CertException("show: no file");
        }
        for (int i = 1; i < args.length; i++) {
            for (var cert : Files.read(Path.of(args[i]))) {
                out.print(Show.text(cert));
            }
        }
        return 0;
    }

    private static int verify(String[] args, java.io.PrintStream out) throws CertException, IOException {
        var certs = new ArrayList<Cert>();
        var trust = Files.systemTrust();
        char[] password = "changeit".toCharArray();
        var at = Instant.now();
        for (int i = 1; i < args.length; i++) {
            if (!args[i].startsWith("--")) {
                certs.addAll(Files.read(Path.of(args[i])));
                continue;
            }
            var option = args[i];
            if (!List.of("--trust", "--password", "--at").contains(option)) {
                throw new CertException("unknown option " + option);
            }
            if (++i == args.length) {
                throw new CertException(option + " needs a value");
            }
            switch (option) {
                case "--trust" -> trust = Path.of(args[i]);
                case "--password" -> password = args[i].toCharArray();
                default -> {
                    try {
                        at = Instant.parse(args[i]);
                    } catch (DateTimeParseException e) {
                        throw new CertException("--at: " + e.getMessage(), e);
                    }
                }
            }
        }
        if (certs.isEmpty()) {
            throw new CertException("verify: no file");
        }
        var result = Verify.verify(certs.get(0), certs.subList(1, certs.size()), Files.trusted(trust, password), at);
        for (int i = 0; i < result.path().size(); i++) {
            out.println(i + ":");
            for (var line : Show.summary(result.path().get(i))) {
                out.println("    " + line);
            }
        }
        for (var problem : result.problems()) {
            out.println("problem: " + problem);
        }
        out.println(result.ok() ? "OK at " + Show.date(at) : "NOT OK at " + Show.date(at));
        return result.ok() ? 0 : 1;
    }
}
