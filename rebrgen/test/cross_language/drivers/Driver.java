// Driver of the cross language test for ebm2java. See ../README.md for the protocol.
import java.io.BufferedReader;
import java.io.FileReader;
import java.io.PrintStream;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.nio.charset.StandardCharsets;
import java.util.regex.Pattern;

public class Driver {
    private static final Pattern ANONYMOUS = Pattern.compile("^tmp\\d+$");

    // BgnError comes from an explicit check in the generated code. Any other
    // throwable (index out of bounds, null pointer, class cast...) is a crash.
    static boolean isCrash(Throwable e) {
        return !(e instanceof BgnGenerated.BgnError);
    }

    static String floatText(double v) {
        if (Double.isNaN(v)) {
            return "\"f:nan\"";
        }
        return String.format("\"f:%016x\"", Double.doubleToRawLongBits(v));
    }

    static String quote(String s) {
        StringBuilder b = new StringBuilder("\"");
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '"' || c == '\\') {
                b.append('\\').append(c);
            }
            else if (c < 0x20) {
                b.append(String.format("\\u%04x", (int) c));
            }
            else {
                b.append(c);
            }
        }
        return b.append('"').toString();
    }

    // A value as JSON, or null when it is absent.
    static String dump(Object v) throws Exception {
        if (v == null) {
            return null;
        }
        if (v instanceof Boolean) {
            return ((Boolean) v) ? "1" : "0";
        }
        if (v instanceof Byte) {
            // a byte is an element of a byte array: unsigned
            return Integer.toString(((Byte) v) & 0xFF);
        }
        if (v instanceof Long && (Long) v < 0) {
            // Java has no u64: a u64 above 2^63 is a negative long with the same bits
            return "\"i64:" + v + "\"";
        }
        if (v instanceof Short || v instanceof Integer || v instanceof Long) {
            return v.toString();
        }
        if (v instanceof Float || v instanceof Double) {
            return floatText(((Number) v).doubleValue());
        }
        if (v instanceof Character) {
            return Integer.toString((Character) v);
        }
        if (v instanceof String) {
            return dump(((String) v).getBytes(StandardCharsets.UTF_8));
        }
        if (v.getClass().isArray()) {
            int n = java.lang.reflect.Array.getLength(v);
            StringBuilder b = new StringBuilder("[");
            for (int i = 0; i < n; i++) {
                if (i > 0) {
                    b.append(',');
                }
                String x = dump(java.lang.reflect.Array.get(v, i));
                b.append(x == null ? "null" : x);
            }
            return b.append(']').toString();
        }
        if (v instanceof Iterable) {
            StringBuilder b = new StringBuilder("[");
            boolean first = true;
            for (Object o : (Iterable<?>) v) {
                if (!first) {
                    b.append(',');
                }
                first = false;
                String x = dump(o);
                b.append(x == null ? "null" : x);
            }
            return b.append(']').toString();
        }
        StringBuilder b = new StringBuilder("{");
        members(v, b, new java.util.HashSet<>());
        return b.append('}').toString();
    }

    static void put(StringBuilder b, String name, String value) {
        if (b.length() > 1) {
            b.append(',');
        }
        b.append(quote(name)).append(':').append(value);
    }

    // The fields of v. An anonymous field (tmpN) that holds a struct belongs to v: it is
    // the storage of a union or of packed bit fields. A key that starts with "?" comes
    // from a getter, which exists for a packed bit field but also for a member of a
    // union, where it gives null when the member is absent.
    static void members(Object v, StringBuilder b, java.util.Set<String> names) throws Exception {
        Class<?> c = v.getClass();
        for (Field f : c.getDeclaredFields()) {
            if (Modifier.isStatic(f.getModifiers()) || f.isSynthetic()) {
                continue;
            }
            f.setAccessible(true);
            Object x = f.get(v);
            if (x == null) {
                continue;
            }
            if (ANONYMOUS.matcher(f.getName()).matches()) {
                if (isStruct(x)) {
                    members(x, b, names);
                }
                else if (x.getClass().isArray() || x instanceof Iterable) {
                    put(b, f.getName(), dump(x));
                }
                continue;
            }
            String d = dump(x);
            if (d != null) {
                put(b, f.getName(), d);
                names.add(f.getName());
            }
        }
        for (Method m : c.getDeclaredMethods()) {
            int mod = m.getModifiers();
            if (!Modifier.isPublic(mod) || Modifier.isStatic(mod) || m.getParameterCount() != 0 ||
                m.getReturnType() == void.class || m.isSynthetic() || m.getName().equals("toString") ||
                m.getName().equals("hashCode")) {
                continue;
            }
            // The storage gave it already, and run.py takes that one. To write both would double the
            // output for each level of a format that holds itself.
            if (names.contains(m.getName())) {
                continue;
            }
            Object x;
            try {
                x = m.invoke(v);
            }
            catch (InvocationTargetException e) {
                continue;  // a getter of a member that is not there
            }
            String d = dump(x);
            if (d != null) {
                put(b, "?" + m.getName(), d);
            }
        }
    }

    static boolean isStruct(Object x) {
        Class<?> c = x.getClass();
        return !c.isArray() && !(x instanceof Iterable) && !(x instanceof Number) && !(x instanceof Boolean) &&
            !(x instanceof String) && !(x instanceof Character);
    }

    static String hex(byte[] data) {
        StringBuilder b = new StringBuilder();
        for (byte x : data) {
            b.append(String.format("%02x", x & 0xFF));
        }
        return b.toString();
    }

    static String message(Throwable e) {
        return e.getClass().getSimpleName() + ": " + e.getMessage();
    }

    // --reuse: one object for all inputs of a format
    static final boolean REUSE = System.getenv("EBM_CROSS_REUSE") != null;
    static final java.util.Map<Class<?>, Object> reused = new java.util.HashMap<>();

    static String run(Class<?> cls, byte[] data) {
        StringBuilder b = new StringBuilder("{");
        Object target;
        BgnGenerated.BgnInput in = new BgnGenerated.BgnInput(data);
        try {
            target = REUSE ? reused.get(cls) : null;
            if (target == null) {
                target = cls.getDeclaredConstructor().newInstance();
                reused.put(cls, target);
            }
            cls.getMethod("decode", BgnGenerated.BgnInput.class).invoke(target, in);
        }
        catch (Throwable e) {
            Throwable t = e instanceof InvocationTargetException ? e.getCause() : e;
            b.append("\"s\":\"decode\",\"e\":").append(quote(message(t)));
            if (isCrash(t)) {
                b.append(",\"c\":true");
            }
            return b.toString();
        }
        b.append("\"n\":").append(in.offset);
        try {
            b.append(",\"v\":").append(dump(target));
        }
        catch (Throwable e) {
            b.append(",\"s\":\"dump\",\"e\":").append(quote(message(e))).append(",\"c\":true");
            return b.toString();
        }
        BgnGenerated.BgnOutput out = new BgnGenerated.BgnOutput();
        try {
            cls.getMethod("encode", BgnGenerated.BgnOutput.class).invoke(target, out);
        }
        catch (Throwable e) {
            Throwable t = e instanceof InvocationTargetException ? e.getCause() : e;
            b.append(",\"s\":\"encode\",\"e\":").append(quote(message(t)));
            if (isCrash(t)) {
                b.append(",\"c\":true");
            }
            return b.toString();
        }
        b.append(",\"s\":\"ok\",\"o\":\"").append(hex(out.toBytes())).append('"');
        return b.toString();
    }

    public static void main(String[] args) throws Exception {
        String cases = args[0];
        int start = Integer.parseInt(args[1]);
        PrintStream stdout = new PrintStream(new java.io.FileOutputStream(java.io.FileDescriptor.out), false, "UTF-8");
        try (BufferedReader r = new BufferedReader(new FileReader(cases, StandardCharsets.UTF_8))) {
            String line;
            for (int i = 0; (line = r.readLine()) != null; i++) {
                if (i < start) {
                    continue;
                }
                int tab = line.indexOf('\t');
                String name = line.substring(0, tab);
                String hexa = line.substring(tab + 1);
                byte[] data = new byte[hexa.length() / 2];
                for (int k = 0; k < data.length; k++) {
                    data[k] = (byte) Integer.parseInt(hexa.substring(2 * k, 2 * k + 2), 16);
                }
                Class<?> cls = Class.forName("BgnGenerated$" + name.replace(".", "$"));
                String res = run(cls, data);
                stdout.print(res + ",\"i\":" + i + "}\n");
                stdout.flush();
            }
        }
    }
}
