import java.math.BigInteger;
import java.nio.charset.StandardCharsets;
import java.time.DateTimeException;
import java.time.Instant;
import java.time.LocalDateTime;
import java.time.ZoneOffset;
import java.util.HexFormat;
import java.util.function.Consumer;

/** From the values of the generated code (X509.java, made from bgn/) to those of Java. */
final class Der {
    private Der() {}

    /** Gives all of the bytes to a decode of the generated code; bytes after the value are an error. */
    static <T> T read(byte[] bytes, T into, java.util.function.BiConsumer<T, X509.BgnInput> decode) throws CertException {
        var in = new X509.BgnInput(bytes);
        try {
            decode.accept(into, in);
        } catch (X509.BgnError e) {
            throw new CertException(e.getMessage(), e);
        }
        if (in.remaining() != 0) {
            throw new CertException(in.remaining() + " bytes after the end of the value");
        }
        return into;
    }

    static byte[] write(Consumer<X509.BgnOutput> encode) {
        var out = new X509.BgnOutput();
        encode.accept(out);
        return out.toBytes();
    }

    /** X.690 8.19: 1.2.840.113549 from the subidentifiers. */
    static String oid(byte[] body) {
        var text = new StringBuilder();
        var value = BigInteger.ZERO;
        for (byte b : body) {
            value = value.shiftLeft(7).or(BigInteger.valueOf(b & 0x7f));
            if (b < 0) {
                continue;
            }
            if (text.isEmpty()) {
                int first = value.min(BigInteger.valueOf(80)).intValue() / 40;
                text.append(first);
                value = value.subtract(BigInteger.valueOf(first * 40L));
            }
            text.append('.').append(value);
            value = BigInteger.ZERO;
        }
        return text.toString();
    }

    static String oid(X509.Oid oid) {
        return oid(oid.body);
    }

    static BigInteger integer(X509.IntegerContents value) {
        return new BigInteger(value.body);
    }

    /** RFC 5280 4.1.2.5: UTCTime is of 1950 to 2049. */
    static Instant time(X509.Time time) throws CertException {
        var text = new String(time.text, StandardCharsets.ISO_8859_1);
        for (int i = 0; i < text.length() - 1; i++) {
            if (text.charAt(i) < '0' || text.charAt(i) > '9') {
                throw new CertException("not a time: " + printable(text));
            }
        }
        int at = time.tag == 0x17 ? 2 : 4;
        int year = Integer.parseInt(text.substring(0, at));
        if (time.tag == 0x17) {
            year += year < 50 ? 2000 : 1900;
        }
        int[] parts = new int[5];
        for (int i = 0; i < 5; i++) {
            parts[i] = Integer.parseInt(text.substring(at + 2 * i, at + 2 * i + 2));
        }
        try {
            return LocalDateTime.of(year, parts[0], parts[1], parts[2], parts[3], parts[4]).toInstant(ZoneOffset.UTC);
        } catch (DateTimeException e) {
            throw new CertException("not a time: " + printable(text));
        }
    }

    /** The text of a string type, or null if the tag is not one. */
    static String string(X509.Any value) {
        return switch (value.tag) {
            case 0x0c -> new String(value.body, StandardCharsets.UTF_8);
            case 0x12, 0x13, 0x16, 0x1a -> new String(value.body, StandardCharsets.US_ASCII);
            case 0x14 -> new String(value.body, StandardCharsets.ISO_8859_1);   // T61String: what everybody does
            case 0x1e -> new String(value.body, StandardCharsets.UTF_16BE);
            case 0x1c -> new String(value.body, java.nio.charset.Charset.forName("UTF-32BE"));
            default -> null;
        };
    }

    static String hex(byte[] bytes) {
        return HexFormat.of().formatHex(bytes);
    }

    /** A certificate can hold any character: none of them may move the cursor of the terminal. */
    static String printable(String text) {
        var out = new StringBuilder();
        text.codePoints().forEach(c -> {
            int type = Character.getType(c);
            if (Character.isISOControl(c) || type == Character.FORMAT || type == Character.SURROGATE
                    || type == Character.LINE_SEPARATOR || type == Character.PARAGRAPH_SEPARATOR) {
                out.append(String.format("\\u{%x}", c));
            } else {
                out.appendCodePoint(c);
            }
        });
        return out.toString();
    }
}
