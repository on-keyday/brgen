// Driver of the cross language test for ebm2csharp. See ../README.md for the protocol.
using System;
using System.Collections;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Text;
using System.Text.RegularExpressions;

public static class Driver {
    static readonly Regex Anonymous = new Regex("^tmp[0-9]+$");
    const BindingFlags Members = BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.DeclaredOnly;

    // BgnError comes from an explicit check in the generated code. Any other exception
    // (index out of range, null reference, invalid cast, overflow...) is a crash.
    static bool IsCrash(Exception e) {
        return !(e is BgnGenerated.BgnError);
    }

    static string Quote(string s) {
        var b = new StringBuilder("\"");
        foreach (char c in s) {
            if (c == '"' || c == '\\') {
                b.Append('\\').Append(c);
            }
            else if (c < 0x20) {
                b.Append("\\u").Append(((int) c).ToString("x4"));
            }
            else {
                b.Append(c);
            }
        }
        return b.Append('"').ToString();
    }

    static string FloatText(double v) {
        if (double.IsNaN(v)) {
            return "\"f:nan\"";
        }
        return "\"f:" + BitConverter.DoubleToInt64Bits(v).ToString("x16") + "\"";
    }

    // A value as JSON, or null when it is absent.
    static string Dump(object v) {
        if (v == null) {
            return null;
        }
        if (v is bool) {
            return (bool) v ? "1" : "0";
        }
        if (v is Enum) {
            return ((Enum) v).ToString("D");
        }
        if (v is float || v is double) {
            return FloatText(Convert.ToDouble(v));
        }
        if (v is char) {
            return ((int) (char) v).ToString(CultureInfo.InvariantCulture);
        }
        if (v is byte || v is sbyte || v is short || v is ushort || v is int || v is uint || v is long || v is ulong) {
            return Convert.ToString(v, CultureInfo.InvariantCulture);
        }
        if (v is string) {
            return Dump(Encoding.UTF8.GetBytes((string) v));
        }
        if (v is IEnumerable) {
            var b = new StringBuilder("[");
            bool first = true;
            foreach (object o in (IEnumerable) v) {
                if (!first) {
                    b.Append(',');
                }
                first = false;
                b.Append(Dump(o) ?? "null");
            }
            return b.Append(']').ToString();
        }
        var s = new StringBuilder("{");
        MembersOf(v, s, new HashSet<string>());
        return s.Append('}').ToString();
    }

    static void Put(StringBuilder b, string name, string value) {
        if (b.Length > 1) {
            b.Append(',');
        }
        b.Append(Quote(name)).Append(':').Append(value);
    }

    static bool IsStruct(object x) {
        return !(x is IEnumerable) && !(x is string) && !(x is Enum) && !x.GetType().IsPrimitive;
    }

    // The fields of v. An anonymous field (tmpN) that holds a struct belongs to v: it is
    // the storage of a union or of packed bit fields. A key that starts with "?" comes
    // from a getter (get_X), which exists for a packed bit field but also for a member of
    // a union, where it gives null when the member is absent.
    static void MembersOf(object v, StringBuilder b, HashSet<string> names) {
        Type t = v.GetType();
        foreach (FieldInfo f in t.GetFields(Members)) {
            if (f.IsStatic || f.Name.Contains("<")) {
                continue;
            }
            object x = f.GetValue(v);
            if (x == null) {
                continue;
            }
            if (Anonymous.IsMatch(f.Name)) {
                if (IsStruct(x)) {
                    MembersOf(x, b, names);
                }
                else if (x is IEnumerable) {
                    Put(b, f.Name, Dump(x));
                }
                continue;
            }
            string d = Dump(x);
            if (d != null) {
                Put(b, f.Name, d);
                names.Add(f.Name);
            }
        }
        foreach (MethodInfo m in t.GetMethods(BindingFlags.Instance | BindingFlags.Public | BindingFlags.DeclaredOnly)) {
            if (m.IsSpecialName || m.GetParameters().Length != 0 || m.ReturnType == typeof(void) || m.IsGenericMethodDefinition) {
                continue;
            }
            string name = m.Name.StartsWith("get_") ? m.Name.Substring(4) : m.Name;
            // The storage gave it already, and run.py takes that one. To write both would double the
            // output for each level of a format that holds itself.
            if (names.Contains(name)) {
                continue;
            }
            object x;
            try {
                x = m.Invoke(v, null);
            }
            catch (TargetInvocationException) {
                continue;  // a getter of a member that is not there
            }
            string d = Dump(x);
            if (d != null) {
                Put(b, "?" + name, d);
            }
        }
    }

    static string Message(Exception e) {
        return e.GetType().Name + ": " + e.Message;
    }

    static Exception Unwrap(Exception e) {
        return e is TargetInvocationException && e.InnerException != null ? e.InnerException : e;
    }

    // --reuse: one object for all inputs of a format
    static readonly bool Reuse = Environment.GetEnvironmentVariable("EBM_CROSS_REUSE") != null;
    static readonly Dictionary<Type, object> reused = new Dictionary<Type, object>();

    static string Run(Type type, byte[] data) {
        var b = new StringBuilder("{");
        object target;
        var input = new BgnGenerated.BgnInput(data);
        try {
            if (!Reuse || !reused.TryGetValue(type, out target)) {
                target = Activator.CreateInstance(type);
                reused[type] = target;
            }
            type.GetMethod("decode", new[] { typeof(BgnGenerated.BgnInput) }).Invoke(target, new object[] { input });
        }
        catch (Exception e) {
            Exception t = Unwrap(e);
            b.Append("\"s\":\"decode\",\"e\":").Append(Quote(Message(t)));
            if (IsCrash(t)) {
                b.Append(",\"c\":true");
            }
            return b.ToString();
        }
        b.Append("\"n\":").Append(input.offset);
        try {
            b.Append(",\"v\":").Append(Dump(target));
        }
        catch (Exception e) {
            b.Append(",\"s\":\"dump\",\"e\":").Append(Quote(Message(Unwrap(e)))).Append(",\"c\":true");
            return b.ToString();
        }
        var output = new BgnGenerated.BgnOutput();
        try {
            type.GetMethod("encode", new[] { typeof(BgnGenerated.BgnOutput) }).Invoke(target, new object[] { output });
        }
        catch (Exception e) {
            Exception t = Unwrap(e);
            b.Append(",\"s\":\"encode\",\"e\":").Append(Quote(Message(t)));
            if (IsCrash(t)) {
                b.Append(",\"c\":true");
            }
            return b.ToString();
        }
        b.Append(",\"s\":\"ok\",\"o\":\"").Append(Convert.ToHexString(output.ToBytes()).ToLowerInvariant()).Append('"');
        return b.ToString();
    }

    public static int Main(string[] args) {
        string cases = args[0];
        int start = int.Parse(args[1], CultureInfo.InvariantCulture);
        var stdout = new StreamWriter(Console.OpenStandardOutput(), new UTF8Encoding(false));
        var types = new Dictionary<string, Type>();
        int i = 0;
        foreach (string line in File.ReadLines(cases, Encoding.UTF8)) {
            if (i >= start) {
                int tab = line.IndexOf('\t');
                string name = line.Substring(0, tab);
                byte[] data = Convert.FromHexString(line.Substring(tab + 1));
                if (!types.TryGetValue(name, out Type type)) {
                    type = typeof(BgnGenerated).Assembly.GetType("BgnGenerated+" + name.Replace(".", "+"), true);
                    types[name] = type;
                }
                stdout.Write(Run(type, data) + ",\"i\":" + i + "}\n");
                stdout.Flush();
            }
            i++;
        }
        return 0;
    }
}
