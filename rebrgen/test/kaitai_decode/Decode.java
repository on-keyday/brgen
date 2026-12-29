import io.kaitai.struct.ByteBufferKaitaiStream;
import io.kaitai.struct.KaitaiStruct;
import java.io.File;
import java.io.PrintStream;
import java.lang.reflect.Constructor;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.*;
import java.util.concurrent.*;
import java.util.stream.Collectors;
import javax.tools.*;

/**
 * Compiles the Java that ksc made from every .ksy, and decodes the inputs with it, all in one JVM.
 * Started by run.py: `java Decode.java <jobs.txt> <directory for the classes> <threads>`. The lines of
 * jobs.txt have their fields after a tab:
 *
 *   job    number, source file, class          type   name, its fields ..     (of the job before it)
 *   param  bool | bytes | int                  input  name, file
 *
 * Prints one JSON array a line: ["compile", number, error] for a file that javac refuses, and
 * [number, name, error or null, value or null] for each input.
 */
public class Decode {
    record Input(String name, String file) {}

    static class Job {
        String number, source, name;
        Map<String, List<String>> types = new HashMap<>();
        List<String> params = new ArrayList<>();
        List<Input> inputs = new ArrayList<>();
    }

    static String norm(String name) {
        return name.toLowerCase(Locale.ROOT).replaceAll("[^a-z0-9]", "");
    }

    static void quote(StringBuilder out, String s) {
        out.append('"');
        for (char c : s.toCharArray()) {
            out.append(c < 0x20 || c > 0x7e || c == '"' || c == '\\' ? String.format("\\u%04x", (int) c) : String.valueOf(c));
        }
        out.append('"');
    }

    /** The value in the form of `plain` in decode.py. */
    static void plain(StringBuilder out, Object value, Job job) throws Throwable {
        if (value == null || value instanceof Boolean) {
            out.append(value);
        } else if (value instanceof byte[] bytes) {
            out.append('[');
            for (int i = 0; i < bytes.length; i++) {
                out.append(i > 0 ? "," : "").append(bytes[i] & 0xff);
            }
            out.append(']');
        } else if (value instanceof List<?> list) {
            out.append('[');
            for (int i = 0; i < list.size(); i++) {
                out.append(i > 0 ? "," : "");
                if (list.get(i) == null) {
                    out.append("\"?\"");
                    continue;
                }
                plain(out, list.get(i), job);
            }
            out.append(']');
        } else if (value instanceof Float || value instanceof Double) {
            double v = ((Number) value).doubleValue();
            out.append(Double.isNaN(v) ? "\"nan\"" : Double.toString(v));
        } else if (value instanceof Number) {
            quote(out, value.toString());
        } else if (value instanceof Enum) {
            quote(out, value.getClass().getMethod("id").invoke(value).toString());
        } else if (value instanceof KaitaiStruct) {
            Map<String, Method> methods = new HashMap<>();
            for (Method m : value.getClass().getDeclaredMethods()) {
                if (m.getParameterCount() == 0 && !m.getName().startsWith("_")) {
                    methods.put(norm(m.getName()), m);
                }
            }
            out.append('{');
            String comma = "";
            for (String field : job.types.get(norm(value.getClass().getSimpleName()))) {
                quote(out.append(comma), field);
                comma = ",";
                out.append(':');
                Method m = methods.get(norm(field));
                if (m == null) {
                    throw new IllegalStateException("no method for " + field);
                }
                try {
                    Object got = m.invoke(value);
                    if (got == null && m.getReturnType().isEnum()) {
                        out.append("\"?\"");
                        continue;
                    }
                    plain(out, got, job);
                } catch (InvocationTargetException e) {
                    throw e.getCause();
                }
            }
            out.append('}');
        } else {
            throw new IllegalStateException("a value of " + value.getClass());
        }
    }

    static String decode(Job job, Input input, ClassLoader loader) {
        StringBuilder out = new StringBuilder("[");
        quote(out, job.number);
        quote(out.append(','), input.name);
        try {
            Constructor<?> make = null;
            for (Constructor<?> c : loader.loadClass(job.name).getConstructors()) {
                make = make == null || c.getParameterCount() > make.getParameterCount() ? c : make;
            }
            Class<?>[] types = make.getParameterTypes();
            Object[] args = new Object[types.length];
            args[0] = new ByteBufferKaitaiStream(Files.readAllBytes(Path.of(input.file)));
            for (int i = 0; i < job.params.size(); i++) {
                Class<?> t = types[3 + i];
                args[3 + i] = switch (job.params.get(i)) {
                    case "bool" -> (Object) false;
                    case "bytes" -> new byte[0];
                    default -> t.isEnum() ? null : t == int.class ? (Object) 0 : (Object) 0L;
                };
            }
            StringBuilder value = new StringBuilder();
            try {
                plain(value, make.newInstance(args), job);
            } catch (InvocationTargetException e) {
                throw e.getCause();
            }
            return out.append(",null,").append(value).append(']').toString();
        } catch (Throwable e) {
            // the message of this one is written by the JVM, in its own words
            String text = e.getClass().getSimpleName() + (e instanceof NullPointerException ? "" : " " + e.getMessage());
            quote(out.append(','), text.substring(0, Math.min(160, text.length())));
            return out.append(",null]").toString();
        }
    }

    /** Compiles the files, without those that have an error: {source file: its first error} */
    static Map<String, String> compile(Collection<String> sources, String classes) {
        JavaCompiler javac = ToolProvider.getSystemJavaCompiler();
        Map<String, String> refused = new TreeMap<>();
        while (true) {
            List<File> left = sources.stream().filter(s -> !refused.containsKey(s)).map(File::new).toList();
            DiagnosticCollector<JavaFileObject> found = new DiagnosticCollector<>();
            StandardJavaFileManager files = javac.getStandardFileManager(found, null, StandardCharsets.UTF_8);
            List<String> options = List.of("-d", classes, "-proc:none", "-nowarn", "-Xmaxerrs", "0", "-cp", System.getProperty("java.class.path"));
            if (left.isEmpty() || javac.getTask(null, files, found, options, null, files.getJavaFileObjectsFromFiles(left)).call()) {
                return refused;
            }
            int before = refused.size();
            for (Diagnostic<? extends JavaFileObject> d : found.getDiagnostics()) {
                if (d.getKind() == Diagnostic.Kind.ERROR && d.getSource() != null) {
                    refused.putIfAbsent(Path.of(d.getSource().toUri()).toString(), d.getMessage(Locale.ROOT).split("\n")[0]);
                }
            }
            if (refused.size() == before) {
                throw new IllegalStateException("javac: " + found.getDiagnostics());
            }
        }
    }

    public static void main(String[] args) throws Exception {
        List<Job> jobs = new ArrayList<>();
        for (String line : Files.readAllLines(Path.of(args[0]))) {
            String[] f = line.split("\t", -1);
            Job job = jobs.isEmpty() ? null : jobs.get(jobs.size() - 1);
            switch (f[0]) {
                case "job" -> {
                    job = new Job();
                    job.number = f[1];
                    job.source = f[2];
                    job.name = f[3];
                    jobs.add(job);
                }
                case "type" -> job.types.put(norm(f[1]), List.of(f).subList(2, f.length));
                case "param" -> job.params.add(f[1]);
                case "input" -> job.inputs.add(new Input(f[1], f[2]));
                default -> throw new IllegalArgumentException(line);
            }
        }
        PrintStream out = new PrintStream(System.out, false, StandardCharsets.US_ASCII);
        Map<String, String> refused = compile(jobs.stream().map(j -> j.source).collect(Collectors.toList()), args[1]);
        ExecutorService pool = Executors.newFixedThreadPool(Integer.parseInt(args[2]));
        try (URLClassLoader loader = new URLClassLoader(new URL[] {Path.of(args[1]).toUri().toURL()}, Decode.class.getClassLoader())) {
            List<Future<String>> rows = new ArrayList<>();
            for (Job job : jobs) {
                if (refused.containsKey(job.source)) {
                    StringBuilder row = new StringBuilder("[\"compile\",");
                    quote(row, job.number);
                    quote(row.append(','), refused.get(job.source));
                    out.println(row.append(']'));
                    continue;
                }
                for (Input input : job.inputs) {
                    rows.add(pool.submit(() -> decode(job, input, loader)));
                }
            }
            for (Future<String> row : rows) {
                out.println(row.get());
            }
        } finally {
            pool.shutdownNow();
        }
        out.flush();
    }
}
