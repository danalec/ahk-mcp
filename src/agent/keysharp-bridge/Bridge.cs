// Managed half of the Keysharp in-process backend (see ../keysharp.h).
//
// The native agent loads this assembly into the running Keysharp process with
// hostfxr's load_assembly_and_get_function_pointer and calls Bootstrap with the
// name of a pipe server the agent owns. Bootstrap returns at once; a worker
// thread waits for Script.TheScript (the constructor runs it only after the
// script compiles), connects back, and serves framed JSON commands.
//
// Everything Keysharp-side is reached by reflection so this assembly carries no
// compile-time dependency on Keysharp.Core and survives version changes.

using System.IO.Pipes;
using System.Reflection;
using System.Text;
using System.Text.Json;

namespace AkhMcp.KeysharpBridge;

// The native side calls through this delegate; LPWStr matches its wchar_t*.
public delegate int NativeEntry([System.Runtime.InteropServices.MarshalAs(System.Runtime.InteropServices.UnmanagedType.LPWStr)] string arg);

public static class Entry
{
    const BindingFlags AnyStatic = BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic;
    const BindingFlags AnyInst = BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic;

    static Assembly _core;
    static Type _scriptType;
    static PropertyInfo _theScriptProp;

    public static int Bootstrap(string pipeName)
    {
        var thread = new Thread(() => Serve(pipeName)) { IsBackground = true, Name = "ahk-mcp-keysharp-bridge" };
        thread.Start();
        return 0;
    }

    static object Script()
    {
        // Read the singleton live: Keysharp constructs a launch-phase Script and
        // later replaces TheScript with the execution-phase one (CompiledUnitLoader),
        // so a cached instance goes stale before the debugger and units exist.
        _core ??= AppDomain.CurrentDomain.GetAssemblies().FirstOrDefault(a => a.GetName().Name == "Keysharp.Core");
        if (_core == null)
            return null;
        _scriptType ??= _core.GetType("Keysharp.Runtime.Script");
        _theScriptProp ??= _scriptType?.GetProperty("TheScript", AnyStatic);
        return _theScriptProp?.GetValue(null);
    }

    static object Member(object obj, string name)
    {
        if (obj == null)
            return null;
        var t = obj.GetType();
        var p = t.GetProperty(name, AnyInst);
        if (p != null)
            return p.GetValue(obj);
        var f = t.GetField(name, AnyInst);
        return f?.GetValue(obj);
    }

    static string Str(object obj, string name) => Member(obj, name)?.ToString() ?? "";

    static void Serve(string pipeName)
    {
        // The script object appears only after Roslyn compilation finishes.
        for (int i = 0; i < 900 && Script() == null; i++)
            Thread.Sleep(100);

        NamedPipeClientStream pipe = null;
        for (int i = 0; i < 100; i++)
        {
            try
            {
                pipe = new NamedPipeClientStream(".", pipeName, PipeDirection.InOut);
                pipe.Connect(200);
                break;
            }
            catch
            {
                pipe?.Dispose();
                pipe = null;
                Thread.Sleep(100);
            }
        }
        if (pipe == null)
            return;

        try
        {
            while (true)
            {
                var lenBuf = ReadExact(pipe, 4);
                if (lenBuf == null)
                    break;
                int len = BitConverter.ToInt32(lenBuf, 0);
                if (len < 0 || len > 32 * 1024 * 1024)
                    break;
                var body = len == 0 ? Array.Empty<byte>() : ReadExact(pipe, len);
                if (body == null)
                    break;
                JsonElement req;
                try
                {
                    req = JsonSerializer.Deserialize<JsonElement>(Encoding.UTF8.GetString(body));
                }
                catch
                {
                    continue;
                }
                string cmd = req.TryGetProperty("cmd", out var c) ? c.GetString() : "";
                if (cmd == "shutdown")
                {
                    Reply(pipe, new Dictionary<string, object> { ["ok"] = true });
                    break;
                }
                Reply(pipe, Handle(cmd, req));
            }
        }
        catch (IOException)
        {
        }
        finally
        {
            pipe.Dispose();
        }
    }

    static byte[] ReadExact(Stream s, int n)
    {
        var buf = new byte[n];
        int got = 0;
        while (got < n)
        {
            int r = s.Read(buf, got, n - got);
            if (r <= 0)
                return null;
            got += r;
        }
        return buf;
    }

    static void Reply(Stream s, Dictionary<string, object> payload)
    {
        var body = Encoding.UTF8.GetBytes(JsonSerializer.Serialize(payload));
        var len = BitConverter.GetBytes(body.Length);
        s.Write(len, 0, 4);
        s.Write(body, 0, body.Length);
        s.Flush();
    }

    static Dictionary<string, object> Handle(string cmd, JsonElement req)
    {
        try
        {
            return cmd switch
            {
                "ping" => Ping(),
                "inspect" => Inspect(),
                "symbols" => Symbols(),
                "eval" => Eval(req),
                "call" => Call(req),
                _ => new Dictionary<string, object> { ["ok"] = false, ["error"] = "unknown bridge command: " + cmd },
            };
        }
        catch (Exception ex)
        {
            return new Dictionary<string, object> { ["ok"] = false, ["error"] = Unwrap(ex).Message };
        }
    }

    static Dictionary<string, object> Err(string message) => new() { ["ok"] = false, ["error"] = message };

    static Exception Unwrap(Exception ex) =>
        ex is TargetInvocationException tie && tie.InnerException != null ? tie.InnerException : ex;

    // eval/call: the AHK-expression seam is proven from script code (a runtime import
    // reopening __Main reads the script's globals and returns the value). But a runtime
    // import only merges into the live __Main when issued from the script's own
    // pseudo-thread / call-frame context; the bridge thread and a scheduler callback
    // lack it, and replicating it means invasive live-call-stack manipulation that risks
    // the running script. Reported as a precise gap rather than shipping fragile state
    // mutation. See docs/keysharp-injection.md for the proven seam and the blocker.
    static Dictionary<string, object> Eval(JsonElement req) => Gap("eval");

    static Dictionary<string, object> Call(JsonElement req) => Gap("call");

    static Dictionary<string, object> Gap(string what) => Err(
        "Keysharp " + what + " is not available from the injected bridge yet: a runtime import must "
        + "run in the script's own call context (docs/keysharp-injection.md); while paused, DBGp "
        + "property_get/property_set inspect and change script variables");

    static Dictionary<string, object> Ping()
    {
        var s = Script();
        return new Dictionary<string, object>
        {
            ["ok"] = true,
            ["runtime"] = "Keysharp",
            ["version"] = _core?.GetName().Version?.ToString() ?? "",
            ["pid"] = Environment.ProcessId,
            ["scriptReady"] = s != null,
            ["mainThreadId"] = Str(s, "ManagedMainThreadID"),
        };
    }

    static Dictionary<string, object> Inspect()
    {
        var s = Script();
        var d = new Dictionary<string, object>
        {
            ["ok"] = true,
            ["runtime"] = "Keysharp",
            ["version"] = _core?.GetName().Version?.ToString() ?? "",
            ["pid"] = Environment.ProcessId,
            ["scriptReady"] = s != null,
        };
        if (s == null)
            return d;
        d["scriptPath"] = Str(s, "scriptPath");
        d["mainThreadId"] = Str(s, "ManagedMainThreadID");
        d["debuggerAttached"] = Member(s, "debugger") != null;
        d["hasExited"] = Member(s, "hasExited") is true;

        var dbgType = _core.GetType("Keysharp.Runtime.Debugging.DebugSession");
        var isInstr = dbgType?.GetMethod("IsInstrumented", AnyStatic);
        if (isInstr != null)
            d["instrumented"] = isInstr.Invoke(null, new[] { s }) is true;

        var threads = Member(s, "Threads");
        var current = Member(threads, "CurrentThread");
        d["pseudoThreadId"] = Str(current, "pseudoThreadId");

        var modules = new List<object>();
        var units = Member(s, "Units");
        var instances = Member(units, "LoadedInstances") as System.Collections.IEnumerable;
        if (instances != null)
        {
            foreach (var inst in instances)
            {
                var m = new Dictionary<string, object>();
                var program = Member(inst, "Program") as Type;
                m["program"] = program?.FullName ?? "";
                var types = new List<string>();
                if (Member(inst, "ModuleTypes") is System.Collections.IEnumerable mt)
                    foreach (var t in mt)
                        if (t is Type ty)
                            types.Add(ty.FullName ?? ty.Name);
                m["types"] = types;
                modules.Add(m);
            }
        }
        d["modules"] = modules;
        return d;
    }

    static Dictionary<string, object> Symbols()
    {
        var s = Script();
        var symbols = new List<object>();
        if (s != null)
        {
            // Builtin surface: the global names the AHK module declares (Variables.AhkDeclaredNames).
            var vars = Member(s, "Vars");
            var ahkNames = vars?.GetType()
                .GetMethod("AhkDeclaredNames", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic)
                ?.Invoke(vars, new object[] { null }) as string[];
            if (ahkNames != null)
                foreach (var n in ahkNames)
                    symbols.Add(new Dictionary<string, object> { ["name"] = n, ["kind"] = "builtin", ["module"] = "AHK" });

            var units = Member(s, "Units");
            if (Member(units, "LoadedInstances") is System.Collections.IEnumerable instances)
            {
                foreach (var inst in instances)
                {
                    if (Member(inst, "ModuleTypes") is not System.Collections.IEnumerable mt)
                        continue;
                    foreach (var t in mt)
                    {
                        if (t is not Type ty)
                            continue;
                        foreach (var m in ty.GetMethods(BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.DeclaredOnly))
                        {
                            if (m.Name.Contains('<') || m.Name.StartsWith("KS_", StringComparison.Ordinal))
                                continue;
                            // Lowered script functions carry an FN_ prefix; report the
                            // script-facing name, as the AHK symbols list does. Injected
                            // eval thunks are an implementation detail, not script symbols.
                            var name = m.Name.StartsWith("FN_", StringComparison.Ordinal) ? m.Name[3..] : m.Name;
                            if (name.StartsWith("McpEval", StringComparison.Ordinal))
                                continue;
                            symbols.Add(new Dictionary<string, object>
                            {
                                ["name"] = name,
                                ["kind"] = "function",
                                ["module"] = ty.FullName ?? ty.Name,
                            });
                        }
                    }
                }
            }
        }
        return new Dictionary<string, object> { ["ok"] = s != null, ["symbols"] = symbols };
    }
}
