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
                "trace_addr" => TraceAddr(),
                "trace_resolve" => TraceResolve(req),
                "modules" => Modules(),
                "dialog_addr" => DialogAddr(),
                "watchpoint_addr" => WatchpointAddr(req),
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

    // eval/call: compile an expression thunk as a runtime import reopening __Main, so it
    // reads the script's live globals, then invoke the lowered FN_ method. The thunk lands
    // on a freshly loaded reopened-module type (not the original EntryModuleType), so it is
    // found by scanning the loaded assemblies. Runs on the script thread while the script
    // runs; inline while stopped at a DBGp breakpoint (no script code runs concurrently).
    static int _evalCounter;

    static Dictionary<string, object> Eval(JsonElement req)
    {
        string expr = req.TryGetProperty("expr", out var e) ? e.GetString() : "";
        return EvalExpression(expr);
    }

    static Dictionary<string, object> Call(JsonElement req)
    {
        string func = req.TryGetProperty("func", out var f) ? f.GetString() : "";
        var args = new List<string>();
        if (req.TryGetProperty("args", out var a) && a.ValueKind == JsonValueKind.Array)
            foreach (var item in a.EnumerateArray())
                args.Add(AhkLiteral(item));
        return EvalExpression(func + "(" + string.Join(", ", args) + ")");
    }

    // Diagnostic: force-JIT DebugCheckpoint.Hit and return its function pointer plus the
    // first bytes there, to tell a precode jump stub from real JITted code.
    static Dictionary<string, object> TraceAddr()
    {
        var core = AppDomain.CurrentDomain.GetAssemblies().FirstOrDefault(a => a.GetName().Name == "Keysharp.Core");
        var dc = core?.GetType("Keysharp.Runtime.DebugCheckpoint");
        var hit = dc?.GetMethod("Hit", BindingFlags.Static | BindingFlags.Public);
        if (hit == null)
            return Err("DebugCheckpoint.Hit not found");
        System.Runtime.CompilerServices.RuntimeHelpers.PrepareMethod(hit.MethodHandle);
        var fp = hit.MethodHandle.GetFunctionPointer();
        long addr = fp.ToInt64();
        var bytes = new byte[16];
        try { System.Runtime.InteropServices.Marshal.Copy(fp, bytes, 0, 16); } catch { }

        // GetFunctionPointer returns a precode (FF25 = jmp [rip+disp32]) that direct call
        // sites bypass; follow it to the actual JITted body, which is what gets called.
        long body = addr;
        var bodyBytes = new byte[16];
        if (bytes[0] == 0xFF && bytes[1] == 0x25)
        {
            int disp = BitConverter.ToInt32(bytes, 2);
            long ptrLoc = addr + 6 + disp;
            try
            {
                body = System.Runtime.InteropServices.Marshal.ReadInt64(new IntPtr(ptrLoc));
                System.Runtime.InteropServices.Marshal.Copy(new IntPtr(body), bodyBytes, 0, 16);
            }
            catch { body = addr; }
        }
        else
        {
            Array.Copy(bytes, bodyBytes, 16);
        }
        return new Dictionary<string, object>
        {
            ["ok"] = true,
            ["addr"] = addr,
            ["bytes"] = Convert.ToHexString(bytes),
            ["body"] = body,
            ["bodyBytes"] = Convert.ToHexString(bodyBytes),
        };
    }

    static Dictionary<string, object> Modules()
    {
        var list = new List<object>();
        foreach (var a in AppDomain.CurrentDomain.GetAssemblies())
        {
            string loc = "";
            try { loc = a.Location; } catch { }
            list.Add(new Dictionary<string, object>
            {
                ["name"] = a.GetName().Name ?? "",
                ["version"] = a.GetName().Version?.ToString() ?? "",
                ["location"] = loc,
                ["dynamic"] = a.IsDynamic,
            });
        }
        return new Dictionary<string, object> { ["ok"] = true, ["assemblies"] = list };
    }

    // Force-JIT a method and follow its precode (FF25 jmp [rip+disp]) to the real body.
    static long MethodBody(MethodInfo mi)
    {
        System.Runtime.CompilerServices.RuntimeHelpers.PrepareMethod(mi.MethodHandle);
        var fp = mi.MethodHandle.GetFunctionPointer();
        long addr = fp.ToInt64();
        var b = new byte[6];
        try { System.Runtime.InteropServices.Marshal.Copy(fp, b, 0, 6); } catch { return addr; }
        if (b[0] == 0xFF && b[1] == 0x25)
        {
            int disp = BitConverter.ToInt32(b, 2);
            try { return System.Runtime.InteropServices.Marshal.ReadInt64(new IntPtr(addr + 6 + disp)); }
            catch { return addr; }
        }
        return addr;
    }

    // Errors.Run(ErrorDialog) shows the runtime error/warning dialog; the agent hooks its
    // body to suppress it headless (returns Continue without showing).
    static Dictionary<string, object> DialogAddr()
    {
        var core = AppDomain.CurrentDomain.GetAssemblies().FirstOrDefault(a => a.GetName().Name == "Keysharp.Core");
        var errors = core?.GetType("Keysharp.Builtins.ErrorDialog");
        var run = errors?.GetMethod("Run", BindingFlags.Static | BindingFlags.NonPublic);
        if (run == null)
            return Err("ErrorDialog.Run not found");
        return new Dictionary<string, object> { ["ok"] = true, ["body"] = MethodBody(run) };
    }

    // Resolve a script global to its static-field address (ldsflda) for a hardware watchpoint.
    static Dictionary<string, object> WatchpointAddr(JsonElement req)
    {
        string var = req.TryGetProperty("var", out var v) ? v.GetString() : "";
        if (string.IsNullOrEmpty(var))
            return Err("watchpoint requires a var name");
        var s = Script();
        var units = Member(s, "Units");
        if (Member(units, "ModuleTypes") is System.Collections.IEnumerable mods)
            foreach (var t in mods)
            {
                if (t is not Type ty)
                    continue;
                var fi = ty.GetField(var, BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.IgnoreCase);
                if (fi == null)
                    continue;
                var dm = new System.Reflection.Emit.DynamicMethod("wpaddr_" + var, typeof(IntPtr), Type.EmptyTypes, ty, true);
                var il = dm.GetILGenerator();
                il.Emit(System.Reflection.Emit.OpCodes.Ldsflda, fi);
                il.Emit(System.Reflection.Emit.OpCodes.Conv_I);
                il.Emit(System.Reflection.Emit.OpCodes.Ret);
                var addr = ((Func<IntPtr>)dm.CreateDelegate(typeof(Func<IntPtr>)))();
                int size;
                try { size = System.Runtime.InteropServices.Marshal.SizeOf(fi.FieldType); }
                catch { size = IntPtr.Size; }
                if (size != 1 && size != 2 && size != 4 && size != 8)
                    size = IntPtr.Size;
                return new Dictionary<string, object>
                {
                    ["ok"] = true,
                    ["addr"] = addr.ToInt64(),
                    ["size"] = size,
                    ["type"] = fi.FieldType.Name,
                    ["module"] = ty.FullName ?? ty.Name,
                };
            }
        return Err("global variable not found for watchpoint: " + var);
    }

    static Dictionary<string, object> TraceResolve(JsonElement req)
    {
        var s = Script();
        var units = Member(s, "Units");
        var ut = units?.GetType();
        var gsl = ut?.GetMethod("GetSourceLine", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
        var gsf = ut?.GetMethod("GetSourceFile", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
        var arr = new List<object>();
        if (req.TryGetProperty("locations", out var locs) && locs.ValueKind == JsonValueKind.Array)
            foreach (var le in locs.EnumerateArray())
            {
                int loc = le.GetInt32();
                var d = new Dictionary<string, object> { ["location"] = loc };
                try { if (gsl != null) d["line"] = Convert.ToInt64(gsl.Invoke(units, new object[] { loc })); } catch { }
                try { if (gsf != null) d["file"] = gsf.Invoke(units, new object[] { loc })?.ToString() ?? ""; } catch { }
                arr.Add(d);
            }
        return new Dictionary<string, object> { ["ok"] = true, ["resolved"] = arr };
    }

    static string AhkLiteral(JsonElement v) => v.ValueKind switch
    {
        JsonValueKind.Number => v.GetRawText(),
        JsonValueKind.True => "true",
        JsonValueKind.False => "false",
        _ => AhkQuote(v.ValueKind == JsonValueKind.String ? v.GetString() : v.ToString()),
    };

    static string AhkQuote(string s) => "\"" + (s ?? "").Replace("`", "``").Replace("\"", "`\"") + "\"";

    static Dictionary<string, object> EvalExpression(string expr)
    {
        var s = Script();
        if (s == null)
            return Err("Keysharp script not ready");
        if (string.IsNullOrWhiteSpace(expr))
            return Err("empty expression");
        string fn = "McpEval" + Interlocked.Increment(ref _evalCounter);
        string snippet = "#NoTrayIcon\n#SingleInstance Off\n#ErrorStdOut\n#Module __Main\n"
            + fn + "() {\n    return (" + expr + ")\n}\n";
        string path = Path.Combine(Path.GetTempPath(), "ahk-mcp-ks-eval-" + Environment.ProcessId + "-" + fn + ".ahk");
        try
        {
            File.WriteAllText(path, snippet);
            Func<object> work = () =>
            {
                var moduleType = _core.GetType("Keysharp.Runtime.Module");
                var import = moduleType?.GetMethod("Import", BindingFlags.Static | BindingFlags.Public);
                if (import == null)
                    throw new InvalidOperationException("Keysharp.Runtime.Module.Import not found");
                var importResult = import.Invoke(null, new object[] { null, path });
                var mi = FindThunk(fn);
                if (mi == null)
                    throw new InvalidOperationException("eval thunk not lowered: FN_" + fn
                        + " (import returned " + (importResult?.GetType().Name ?? "<null>") + ")");
                return mi.Invoke(null, Array.Empty<object>());
            };
            object result = DebuggerPaused(s) ? work() : MarshalToScriptThread(s, work);
            return new Dictionary<string, object> { ["ok"] = true, ["result"] = CoerceString(result) };
        }
        catch (Exception ex)
        {
            return Err(Unwrap(ex).Message);
        }
        finally
        {
            try { File.Delete(path); } catch { }
        }
    }

    // The reopened __Main thunk is a static FN_ method on a freshly loaded nested type
    // (KS_Reopened_N); scan the loaded assemblies for it. Keysharp canonicalises the
    // function name's case, so the match is case-insensitive. Newest assembly first: the
    // thunk is always in the most recently loaded one, so this stays cheap as units grow.
    static MethodInfo FindThunk(string fn)
    {
        string target = "FN_" + fn;
        const BindingFlags flags = BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.IgnoreCase;
        var asms = AppDomain.CurrentDomain.GetAssemblies();
        for (int i = asms.Length - 1; i >= 0; i--)
        {
            Type[] types;
            try { types = asms[i].GetTypes(); }
            catch (ReflectionTypeLoadException ex) { types = ex.Types; }
            catch { continue; }
            foreach (var t in types)
            {
                if (t == null)
                    continue;
                var mi = t.GetMethod(target, flags);
                if (mi != null)
                    return mi;
            }
        }
        return null;
    }

    static bool DebuggerPaused(object s)
    {
        var dbg = Member(s, "debugger");
        if (dbg == null)
            return false;
        var sf = dbg.GetType().GetField("state", BindingFlags.Instance | BindingFlags.NonPublic);
        string name = sf?.GetValue(dbg)?.ToString() ?? "";
        return name == "Break" || name == "Starting";
    }

    static object MarshalToScriptThread(object s, Func<object> work)
    {
        var sched = Member(s, "UIEventScheduler");
        if (sched == null)
            return work();
        var mi = sched.GetType().GetMethods(BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic)
            .FirstOrDefault(m => m.Name == "EnqueueCallback" && m.GetParameters().Length == 3
                && m.GetParameters()[0].ParameterType == typeof(Action));
        if (mi == null)
            return work();
        var queueType = mi.GetParameters()[1].ParameterType;
        object interactive = Enum.ToObject(queueType, 1); // ScriptEventQueue.Interactive
        using var ev = new ManualResetEventSlim(false);
        object res = null;
        Exception err = null;
        Action cb = () =>
        {
            try { res = work(); }
            catch (Exception e) { err = e; }
            finally { ev.Set(); }
        };
        mi.Invoke(sched, new object[] { cb, interactive, 0L });
        if (!ev.Wait(15000))
            throw new TimeoutException("eval timed out: the script thread is not pumping events (continue the script, or eval while it runs)");
        if (err != null)
            throw err;
        return res;
    }

    static string CoerceString(object v) => v switch
    {
        null => "",
        string str => str,
        _ => v.ToString() ?? "",
    };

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
