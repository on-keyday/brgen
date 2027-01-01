/** What is wrong with a file or a certificate, for the user. */
final class CertException extends Exception {
    CertException(String message) {
        super(message);
    }

    CertException(String message, Throwable cause) {
        super(message, cause);
    }
}
