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

using System.Collections;
using System.IO.Pipes;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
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
                "trace_addr" => TraceTarget(true, req),
                "trace_body" => TraceTarget(false, req),
                "trace_resolve" => TraceResolve(req),
                "modules" => Modules(),
                "dialog_addr" => DialogAddr(),
                "watchpoint_addr" => WatchpointAddr(req),
                "run_native" => RunNative(req),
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
    static long _evalReclaims;
    static long _evalKeeps;
    static long _evalUnloaded;
    static string _lastReclaimSkip = "";
    static string _lastEvalAlcDiag = "";
    static readonly object _evalCtxSync = new();
    static readonly List<AssemblyLoadContext> _keptEvalContexts = new();
    static readonly List<WeakReference> _pendingUnloads = new();

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    delegate void NativeVoidCallback(nint ctx);

    static Dictionary<string, object> RunNative(JsonElement req)
    {
        long fn = req.TryGetProperty("fn", out var fv) ? fv.GetInt64() : 0;
        long ctx = req.TryGetProperty("ctx", out var cv) ? cv.GetInt64() : 0;
        if (fn == 0)
            return Err("invalid native callback");
        var cb = Marshal.GetDelegateForFunctionPointer<NativeVoidCallback>(new IntPtr(fn));
        var s = Script();
        Func<object> work = () => { cb(new IntPtr(ctx)); return null; };
        if (s != null && !DebuggerPaused(s))
            MarshalToScriptThread(s, work);
        else
            work();
        return new Dictionary<string, object> { ["ok"] = true };
    }

    sealed class EvalLoadContext : AssemblyLoadContext
    {
        readonly AssemblyLoadContext _parent;
        readonly Func<AssemblyName, Assembly> _resolveShared;
        readonly Func<Assembly, string, nint> _resolveNative;

        internal EvalLoadContext(AssemblyLoadContext parent,
                                 Func<AssemblyName, Assembly> resolveShared,
                                 Func<Assembly, string, nint> resolveNative)
            : base("ahk-mcp-eval", isCollectible: true)
        {
            _parent = parent;
            _resolveShared = resolveShared;
            _resolveNative = resolveNative;
        }

        protected override Assembly Load(AssemblyName assemblyName)
        {
            if (_parent != null)
            {
                foreach (var a in _parent.Assemblies)
                {
                    if (string.Equals(a.GetName().Name, assemblyName.Name, StringComparison.OrdinalIgnoreCase))
                        return a;
                }
            }
            if (_resolveShared != null)
            {
                try { return _resolveShared(assemblyName); } catch { }
            }
            return null;
        }

        protected override nint LoadUnmanagedDll(string unmanagedDllName)
        {
            if (_resolveNative != null)
            {
                try
                {
                    var h = _resolveNative(typeof(Entry).Assembly, unmanagedDllName);
                    if (h != 0)
                        return h;
                }
                catch { }
            }
            return base.LoadUnmanagedDll(unmanagedDllName);
        }
    }

    sealed class EvalOutcome
    {
        internal string Result;
        internal WeakReference AlcWeak;
        internal bool Reclaimed;
        internal string Diag;
    }

    static Func<AssemblyName, Assembly> _plcResolveShared;
    static Func<Assembly, string, nint> _plcResolveNative;
    static bool _plcLookedUp;

    static void EnsureProgramLoadResolvers()
    {
        if (_plcLookedUp || _core == null)
            return;
        _plcLookedUp = true;
        try
        {
            var plc = _core.GetType("Keysharp.Runtime.ProgramLoadContext");
            var rs = plc?.GetMethod("ResolveShared", BindingFlags.Static | BindingFlags.NonPublic | BindingFlags.Public);
            if (rs != null)
                _plcResolveShared = (Func<AssemblyName, Assembly>)rs.CreateDelegate(typeof(Func<AssemblyName, Assembly>));
            var rn = plc?.GetMethod("ResolveNative", BindingFlags.Static | BindingFlags.NonPublic | BindingFlags.Public);
            if (rn != null)
                _plcResolveNative = (Func<Assembly, string, nint>)rn.CreateDelegate(typeof(Func<Assembly, string, nint>));
        }
        catch { }
    }

    static void DrainPendingUnloads()
    {
        bool anyPending;
        lock (_evalCtxSync)
            anyPending = _pendingUnloads.Count > 0;
        if (anyPending)
        {
            GC.Collect(GC.MaxGeneration, GCCollectionMode.Forced, blocking: true, compacting: true);
            GC.WaitForPendingFinalizers();
            GC.Collect(GC.MaxGeneration, GCCollectionMode.Forced, blocking: true, compacting: true);
        }
        lock (_evalCtxSync)
        {
            for (int i = _pendingUnloads.Count - 1; i >= 0; i--)
            {
                if (!_pendingUnloads[i].IsAlive)
                {
                    _pendingUnloads.RemoveAt(i);
                    Interlocked.Increment(ref _evalUnloaded);
                }
            }
        }
    }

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

    static byte[] ReadCode(long addr, int count)
    {
        var bytes = new byte[count];
        try { Marshal.Copy(new IntPtr(addr), bytes, 0, count); } catch { }
        return bytes;
    }

    static long ReadPtr(long addr)
    {
        try { return Marshal.ReadInt64(new IntPtr(addr)); } catch { return 0; }
    }

    // Follow a method's entry chain to executable code. Under tiered compilation the
    // precode's target moves: first a call-counting stub (48 8B 05 .. 66 FF 08 .. FF 25),
    // then a jump thunk (48 B8 imm64 FF E0) pointing at the promoted body. The fixup
    // precode (4C 8B 15 disp; FF 25 disp) is followed too. Callers hook the final address
    // and re-hook when it changes.
    static long ResolveCode(long start, long stopAt, out string chain)
    {
        long t = start;
        var hops = new List<string>();
        for (int hop = 0; hop < 16; hop++)
        {
            // The agent's inline hook patches the hooked body's prologue with a jump;
            // stop before following our own patch (the native side passes its target).
            if (stopAt != 0 && t == stopAt)
                break;
            var b = ReadCode(t, 32);
            long next = t;
            if (b[0] == 0xFF && b[1] == 0x25)
            {
                next = ReadPtr(t + 6 + BitConverter.ToInt32(b, 2));
            }
            else if (b[0] == 0x4C && b[1] == 0x8B && b[2] == 0x15 && b[7] == 0xFF && b[8] == 0x25)
            {
                next = ReadPtr(t + 13 + BitConverter.ToInt32(b, 9));
            }
            else if (b[0] == 0x48 && b[1] == 0x8B && b[2] == 0x05 && b[7] == 0x66 && b[8] == 0xFF && b[9] == 0x08)
            {
                next = ReadPtr(t + 18 + BitConverter.ToInt32(b, 14));
            }
            else if (b[0] == 0x48 && b[1] == 0xB8 && b[10] == 0xFF && b[11] == 0xE0)
            {
                next = BitConverter.ToInt64(b, 2);
            }
            else if (b[0] == 0xE9)
            {
                next = t + 5 + BitConverter.ToInt32(b, 1);  // rel32 jmp (tier jump stub)
            }
            else if (b[0] == 0xEB)
            {
                next = t + 2 + (sbyte)b[1];                // rel8 jmp
            }
            if (next == 0 || next == t)
                break;
            t = next;
            hops.Add("0x" + t.ToString("X"));
        }
        chain = string.Join(" -> ", hops);
        return t;
    }

    static int _frameLocOffset = int.MinValue;
    static string _lastTraceKind = null;
    static MethodInfo _lastTraceMethod = null;

    // Managed offset of CallStack.Frame.Location, discovered by writing a sentinel
    // through reflection into a fresh Frame and scanning its object memory (managed
    // class layouts are not marshalable, so Marshal.OffsetOf cannot answer this).
    static int FrameLocationOffset()
    {
        if (_frameLocOffset != int.MinValue)
            return _frameLocOffset;
        _frameLocOffset = -1;
        try
        {
            var frameType = _core?.GetType("Keysharp.Runtime.CallStack+Frame");
            var fi = frameType?.GetField("Location", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
            if (fi == null)
                return _frameLocOffset;
            object obj = System.Runtime.CompilerServices.RuntimeHelpers.GetUninitializedObject(frameType);
            const int sentinel = 0x4D4C5043;
            fi.SetValue(obj, sentinel);
            IntPtr p = System.Runtime.CompilerServices.Unsafe.As<object, IntPtr>(ref obj);
            for (int off = 8; off <= 128; off += 4)
                if (Marshal.ReadInt32(p, off) == sentinel)
                {
                    _frameLocOffset = off;
                    break;
                }
        }
        catch { }
        return _frameLocOffset;
    }

    // Resolve the trace anchor's current executable body. With a debugger attached the
    // anchor is DebugSession.OnCheckpoint(self, frame): tier-1 callers inline the tiny
    // DebugCheckpoint.Hit, but OnCheckpoint is too large to inline and still runs for
    // every statement (the frame carries the location). Without a debugger (one-shot
    // trace) the anchor is DebugCheckpoint.Hit(frame, location, column).
    static Dictionary<string, object> TraceTarget(bool prepare, JsonElement req)
    {
        long stopAt = 0;
        if (req.ValueKind == JsonValueKind.Object && req.TryGetProperty("stop", out var sp)
            && sp.ValueKind == JsonValueKind.Number)
            stopAt = sp.GetInt64();
        var s = Script();
        var core = _core ?? AppDomain.CurrentDomain.GetAssemblies().FirstOrDefault(a => a.GetName().Name == "Keysharp.Core");
        bool hasDebugger = Member(s, "debugger") != null;
        string kind = "hit";
        int locOff = 0;
        MethodInfo target = null;
        if (hasDebugger)
        {
            var ds = core?.GetType("Keysharp.Runtime.Debugging.DebugSession");
            var onCp = ds?.GetMethod("OnCheckpoint", AnyInst);
            int off = FrameLocationOffset();
            if (onCp != null && off > 0)
            {
                target = onCp;
                kind = "checkpoint";
                locOff = off;
            }
        }
        if (target == null)
        {
            var dc = core?.GetType("Keysharp.Runtime.DebugCheckpoint");
            target = dc?.GetMethod("Hit", BindingFlags.Static | BindingFlags.Public);
            if (target == null)
                return Err("DebugCheckpoint.Hit not found");
            kind = "hit";
            locOff = 0;
        }
        // Prepare when forced or when the anchor kind/method changes (e.g. attach
        // switches Hit -> OnCheckpoint once the debugger connects); polling the same
        // anchor does not re-prepare, so tier promotion is left alone.
        if (prepare || kind != _lastTraceKind || !ReferenceEquals(target, _lastTraceMethod))
        {
            System.Runtime.CompilerServices.RuntimeHelpers.PrepareMethod(target.MethodHandle);
            _lastTraceKind = kind;
            _lastTraceMethod = target;
        }
        var fp = target.MethodHandle.GetFunctionPointer();
        long addr = fp.ToInt64();
        var bytes = ReadCode(addr, 16);
        long body = ResolveCode(addr, stopAt, out string chain);
        var bodyBytes = ReadCode(body, 16);
        return new Dictionary<string, object>
        {
            ["ok"] = true,
            ["kind"] = kind,
            ["locationOffset"] = locOff,
            ["hasDebugger"] = hasDebugger,
            ["addr"] = addr,
            ["bytes"] = Convert.ToHexString(bytes),
            ["body"] = body,
            ["bodyBytes"] = Convert.ToHexString(bodyBytes),
            ["chain"] = chain,
        };
    }

    static Dictionary<string, object> Modules()
    {
        DrainPendingUnloads();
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
        DrainPendingUnloads();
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
            Func<object> work = () => RunEvalInCollectibleContext(s, fn, path);
            var outcome = (EvalOutcome)(DebuggerPaused(s) ? work() : MarshalToScriptThread(s, work));
            if (outcome != null && outcome.Reclaimed && outcome.AlcWeak != null)
            {
                Thread.Sleep(15);
                for (int i = 0; i < 10 && outcome.AlcWeak.IsAlive; i++)
                {
                    GC.Collect(GC.MaxGeneration, GCCollectionMode.Forced, blocking: true, compacting: true);
                    GC.WaitForPendingFinalizers();
                    GC.Collect(GC.MaxGeneration, GCCollectionMode.Forced, blocking: true, compacting: true);
                    if (!outcome.AlcWeak.IsAlive)
                        break;
                    Thread.Sleep(15);
                }
                if (!outcome.AlcWeak.IsAlive)
                {
                    _lastEvalAlcDiag = "unloaded";
                    Interlocked.Increment(ref _evalUnloaded);
                }
                else
                {
                    _lastEvalAlcDiag = "alive_after_gc:" + (outcome.Diag ?? "");
                    lock (_evalCtxSync)
                        _pendingUnloads.Add(outcome.AlcWeak);
                }
            }
            else if (outcome != null && !string.IsNullOrEmpty(outcome.Diag))
            {
                _lastEvalAlcDiag = outcome.Diag;
            }
            return new Dictionary<string, object> { ["ok"] = true, ["result"] = outcome?.Result ?? "" };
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

    [MethodImpl(MethodImplOptions.NoInlining)]
    static EvalOutcome RunEvalInCollectibleContext(object s, string fn, string path)
    {
        var moduleType = _core.GetType("Keysharp.Runtime.Module");
        var import = moduleType?.GetMethod("Import", BindingFlags.Static | BindingFlags.Public);
        if (import == null)
            throw new InvalidOperationException("Keysharp.Runtime.Module.Import not found");
        var units = Member(s, "Units");
        int before = InstanceCount(units);
        var namesBefore = DeclaredNames(s, units);

        // Snapshot entry ModuleScope.names before import so reclaim can restore it atomically.
        var snapVars = Member(s, "Vars");
        var snapEntryType = PropGet(units, "EntryModuleType") as Type;
        var snapModMap = snapVars != null ? GetField(snapVars, "modules") as IDictionary : null;
        var entryScope = (snapModMap != null && snapEntryType != null && snapModMap.Contains(snapEntryType))
            ? snapModMap[snapEntryType] : null;
        var prevEntryNames = entryScope != null ? GetField(entryScope, "names") : null;

        EnsureProgramLoadResolvers();
        FieldInfo ctxField = units?.GetType().GetField("<Context>k__BackingField", AnyMember);
        var origCtx = ctxField?.GetValue(units) as AssemblyLoadContext;
        EvalLoadContext evalAlc = null;
        WeakReference alcWeak = null;
        string diag = "";
        if (ctxField == null)
            diag = "no_ctx_field";
        else if (origCtx == null)
            diag = "orig_null";
        else
        {
            evalAlc = new EvalLoadContext(origCtx, _plcResolveShared, _plcResolveNative);
            alcWeak = new WeakReference(evalAlc, trackResurrection: true);
        }

        object importResult = null;
        if (evalAlc != null)
        {
            ctxField.SetValue(units, evalAlc);
            try { importResult = import.Invoke(null, new object[] { null, path }); }
            finally { ctxField.SetValue(units, origCtx); }
        }
        else
        {
            importResult = import.Invoke(null, new object[] { null, path });
        }

        MethodInfo mi = null;
        string resultStr = "";
        bool reclaimed = false;
        try
        {
            mi = evalAlc != null ? FindThunkInAssemblies(evalAlc.Assemblies, fn) : null;
            mi ??= FindThunk(fn);
            if (mi == null)
                throw new InvalidOperationException("eval thunk not lowered: FN_" + fn
                    + " (import returned " + (importResult?.GetType().Name ?? "<null>") + ")");
            var thunkAsm = mi.DeclaringType?.Assembly;
            if (thunkAsm != null && !thunkAsm.IsCollectible)
                diag = "asm_not_collectible:" + thunkAsm.IsCollectible + ":"
                    + (AssemblyLoadContext.GetLoadContext(thunkAsm)?.GetType().Name ?? "<null>");
            else if (string.IsNullOrEmpty(diag))
                diag = "ok_collectible";
            resultStr = CoerceString(mi.Invoke(null, Array.Empty<object>()));
        }
        finally
        {
            try { reclaimed = TryReclaimEvalImport(s, units, before, namesBefore, fn, mi, entryScope, prevEntryNames); }
            catch (Exception ex)
            {
                _lastReclaimSkip = Unwrap(ex).Message;
                Interlocked.Increment(ref _evalKeeps);
                reclaimed = false;
            }
            if (evalAlc != null)
            {
                if (reclaimed)
                {
                    mi = null;
                    importResult = null;
                    evalAlc.Unload();
                }
                else
                {
                    lock (_evalCtxSync)
                        _keptEvalContexts.Add(evalAlc);
                    alcWeak = null;
                    diag = "kept";
                }
            }
        }
        return new EvalOutcome { Result = resultStr, AlcWeak = alcWeak, Reclaimed = reclaimed, Diag = diag };
    }

    // ---- eval module reclaim ----
    // Each eval runtime-imports a small reopened __Main module. Keysharp's unit registry
    // is append-only with no public unload API, so the bridge reclaims the instance the
    // import just added: it validates the shape, then rewrites Keysharp's ScriptUnits
    // state and the ModuleImports compiled-graph cache without the new instance. Modules
    // that declare new names (e.g. `x := 1` creating a global) are kept so the new names
    // stay visible to later evals and the script. Failure is non-fatal: the module is
    // left in place and counted as kept.

    const BindingFlags AnyMember = BindingFlags.Instance | BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic;

    static object GetField(object obj, string name)
    {
        for (var t = obj?.GetType(); t != null; t = t.BaseType)
        {
            var f = t.GetField(name, BindingFlags.Instance | BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic);
            if (f != null)
                return f.GetValue(obj);
        }
        return null;
    }

    static void SetField(object obj, string name, object value)
    {
        var f = obj.GetType().GetField(name, BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
        if (f == null)
            throw new MissingFieldException(obj.GetType().Name, name);
        f.SetValue(obj, value);
    }

    static object PropGet(object obj, string name)
    {
        for (var t = obj?.GetType(); t != null; t = t.BaseType)
        {
            var p = t.GetProperty(name, AnyMember);
            if (p != null)
                return p.GetValue(obj);
            var f = t.GetField(name, AnyMember);
            if (f != null)
                return f.GetValue(obj);
        }
        return null;
    }

    static void PropSet(object obj, string name, object value)
    {
        var p = obj.GetType().GetProperty(name, AnyMember);
        if (p == null)
            throw new MissingMemberException(obj.GetType().Name, name);
        p.SetValue(obj, value);
    }

    static int InstanceCount(object units)
    {
        return (PropGet(units, "LoadedInstances") as Array)?.Length ?? 0;
    }

    static HashSet<string> DeclaredNames(object s, object units)
    {
        var set = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        try
        {
            var vars = Member(s, "Vars");
            var m = vars?.GetType().GetMethod("DeclaredNames", AnyInst);
            var entryType = PropGet(units, "EntryModuleType") as Type;
            if (m != null && entryType != null && m.Invoke(vars, new object[] { entryType }) is string[] names)
                foreach (var n in names)
                    set.Add(n);
        }
        catch { }
        return set;
    }

    static Array PrefixArray(Array src, int count)
    {
        var dst = Array.CreateInstance(src.GetType().GetElementType(), count);
        Array.Copy(src, 0, dst, 0, count);
        return dst;
    }

    static Array ListToArray(Type elemType, List<object> items)
    {
        var dst = Array.CreateInstance(elemType, items.Count);
        for (int i = 0; i < items.Count; i++)
            dst.SetValue(items[i], i);
        return dst;
    }

    static object RebuildDict(object dict, Func<object, object, bool> drop)
    {
        var nd = Activator.CreateInstance(dict.GetType());
        var oldD = (IDictionary)dict;
        var newD = (IDictionary)nd;
        foreach (DictionaryEntry e in oldD)
            if (!drop(e.Key, e.Value))
                newD.Add(e.Key, e.Value);
        return nd;
    }

    static int RefIndex(object graphModuleRef)
    {
        return graphModuleRef == null ? -1 : Convert.ToInt32(PropGet(graphModuleRef, "InstanceIndex"));
    }

    static bool TryReclaimEvalImport(object s, object units, int before, HashSet<string> namesBefore, string fn, MethodInfo thunk,
                                     object entryScope = null, object prevEntryNames = null)
    {
        void Skip(string reason)
        {
            _lastReclaimSkip = reason;
            Interlocked.Increment(ref _evalKeeps);
        }
        if (thunk == null || units == null)
        {
            Skip("eval thunk missing");
            return false;
        }
        var thunkAsm = thunk.DeclaringType?.Assembly;
        var instArr = PropGet(units, "LoadedInstances") as Array;
        if (thunkAsm == null || instArr == null || instArr.Length <= before)
        {
            Skip("no new unit instance");
            return false;
        }
        int after = instArr.Length;
        var removed = new List<object>();
        for (int i = before; i < after; i++)
        {
            var inst = instArr.GetValue(i);
            if (!ReferenceEquals(GetField(inst, "Assembly"), thunkAsm))
            {
                Skip("trailing instance is not the eval assembly");
                return false;
            }
            removed.Add(inst);
        }
        // Kept instances must not bind the removed tail.
        for (int i = 0; i < before; i++)
        {
            var inst = instArr.GetValue(i);
            if (GetField(inst, "Bindings") is int[] bindings)
                foreach (var idx in bindings)
                    if (idx >= before)
                    {
                        Skip("kept instance binds the eval module");
                        return false;
                    }
        }
        var namesAfter = DeclaredNames(s, units);
        var addedNames = new List<string>();
        foreach (var n in namesAfter)
            if (!namesBefore.Contains(n))
            {
                if (!string.Equals(n, fn, StringComparison.OrdinalIgnoreCase)
                    && !string.Equals(n, "FN_" + fn, StringComparison.OrdinalIgnoreCase))
                {
                    Skip("eval declared a new name: " + n);
                    return false;
                }
                addedNames.Add(n);
            }
        var removedAsms = new HashSet<Assembly>();
        var removedTypes = new HashSet<Type>();
        foreach (var inst in removed)
        {
            if (GetField(inst, "Assembly") is Assembly a)
                removedAsms.Add(a);
            if (GetField(inst, "ModuleTypes") is Type[] mts)
                foreach (var t in mts)
                    removedTypes.Add(t);
            if (GetField(inst, "Program") is Type pt)
                removedTypes.Add(pt);
        }
        var state = GetField(units, "state");
        if (state == null)
        {
            Skip("ScriptUnits state missing");
            return false;
        }
        var oldInstances = PropGet(state, "Instances") as Array;
        if (oldInstances == null || oldInstances.Length != after)
        {
            Skip("registry state shape changed");
            return false;
        }
        var bodies = GetField(units, "bodies") as IDictionary;
        if (bodies != null)
            foreach (DictionaryEntry e in bodies)
                if (e.Key is Type t && removedAsms.Contains(t.Assembly))
                {
                    Skip("eval module has a pending body");
                    return false;
                }
        object newState;
        try
        {
            newState = BuildPrunedState(state, oldInstances, before, removed, removedAsms, removedTypes);
        }
        catch (Exception ex)
        {
            Skip("state prune failed: " + Unwrap(ex).Message);
            return false;
        }
        var imports = Member(s, "Imports");
        var sync = imports == null ? null : GetField(imports, "sync");
        var program = imports == null ? null : GetField(imports, "program");
        object newProgram = null;
        if (imports != null && program != null && !TryPruneGraph(program, before, out newProgram))
        {
            Skip("import graph shape does not match");
            return false;
        }
        Type canonical = null;
        if (addedNames.Count > 0)
        {
            var canonDict = PropGet(state, "CanonicalModules") as IDictionary;
            foreach (var t in removedTypes)
                if (canonDict != null && canonDict.Contains(t) && canonDict[t] is Type c)
                {
                    canonical = c;
                    break;
                }
            canonical ??= PropGet(units, "EntryModuleType") as Type;
        }
        // ---- mutate (validated above) ----
        if (sync != null)
            Monitor.Enter(sync);
        try
        {
            if (imports != null)
            {
                if (GetField(imports, "imported") is IDictionary imported)
                {
                    var dropKeys = new List<object>();
                    foreach (DictionaryEntry e in imported)
                        if (e.Value is Type ty && removedAsms.Contains(ty.Assembly))
                            dropKeys.Add(e.Key);
                    foreach (var k in dropKeys)
                        imported.Remove(k);
                }
                if (program != null)
                    SetField(imports, "program", newProgram);
            }
            SetField(units, "state", newState);
            if (GetField(units, "gates") is IDictionary gates)
            {
                var dropKeys = new List<object>();
                foreach (DictionaryEntry e in gates)
                    if (e.Key is Type t && removedAsms.Contains(t.Assembly))
                        dropKeys.Add(e.Key);
                foreach (var k in dropKeys)
                    gates.Remove(k);
            }
            if (GetField(units, "pendingStarts") is IDictionary pending)
            {
                var dropKeys = new List<object>();
                foreach (DictionaryEntry e in pending)
                    if (e.Key is Type t && removedAsms.Contains(t.Assembly))
                        dropKeys.Add(e.Key);
                lock (bodies ?? new object())
                {
                    foreach (var k in dropKeys)
                        pending.Remove(k);
                }
            }
            if (entryScope != null && prevEntryNames != null)
                SetField(entryScope, "names", prevEntryNames);
            else
                RemoveModuleNames(s, canonical, addedNames);
            bool DropsType(object k) => k is Type t && (removedAsms.Contains(t.Assembly) || removedTypes.Contains(t));
            RemoveMatchingDictKeys(GetField(s, "startedModules"), DropsType);
            RemoveMatchingDictKeys(GetField(s, "declarationDefaults"), DropsType);
            RemoveMatchingDictKeys(GetField(s, "startupDefaults"), DropsType);
            var varsObj = Member(s, "Vars");
            if (varsObj != null)
            {
                RemoveMatchingDictKeys(GetField(varsObj, "modules"), DropsType);
                RemoveMatchingDictKeys(GetField(varsObj, "ahkObjects"), DropsType);
                RemoveMatchingDictKeys(GetField(varsObj, "VariableRefs"),
                    k => GetField(k, "Item1") is Type t && (removedAsms.Contains(t.Assembly) || removedTypes.Contains(t)));
            }
            var rd = Member(s, "ReflectionsData");
            if (rd != null)
            {
                RemoveMatchingDictKeys(GetField(rd, "staticFields"), DropsType);
                RemoveMatchingDictKeys(GetField(rd, "typeToStringMethods"), DropsType);
                RemoveMatchingDictKeys(GetField(rd, "typeToStringStaticMethods"), DropsType);
                RemoveMatchingDictKeys(GetField(rd, "typeToStringProperties"), DropsType);
                RemoveMatchingDictValues(GetField(rd, "assemblies"),
                    v => v is Assembly a && removedAsms.Contains(a));
                RemoveMatchingDictValues(GetField(rd, "stringToTypes"), DropsType);
            }
            try
            {
                var fd = GetField(s, "functionData") ?? Member(s, "FunctionData");
                if (fd != null)
                {
                    RemoveMatchingDictKeys(GetField(fd, "methodFunctions"),
                        k => k is MethodInfo m && m.DeclaringType != null
                             && (removedAsms.Contains(m.DeclaringType.Assembly) || removedTypes.Contains(m.DeclaringType)));
                    var lfu = GetField(fd, "cachedKeysharpFunc");
                    if (lfu is IEnumerable lfuEnum)
                    {
                        var rmLfu = lfu.GetType().GetMethods(BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic)
                            .FirstOrDefault(m => m.Name == "TryRemove" && m.GetParameters().Length == 2);
                        if (rmLfu != null)
                        {
                            var dropDel = new List<object>();
                            foreach (var item in lfuEnum)
                            {
                                if (PropGet(item, "Key") is Delegate del && del.Method?.DeclaringType is { } dt
                                    && (removedAsms.Contains(dt.Assembly) || removedTypes.Contains(dt)))
                                    dropDel.Add(del);
                            }
                            foreach (var del in dropDel)
                            {
                                try { rmLfu.Invoke(lfu, new object[] { del, null }); } catch { }
                            }
                        }
                    }
                }
            }
            catch { }
            var loader = _core?.GetType("Keysharp.Runtime.CompiledUnitLoader");
            var table = loader?.GetField("registrations", BindingFlags.Static | BindingFlags.NonPublic)?.GetValue(null);
            var tableRemove = table?.GetType().GetMethod("Remove", new[] { typeof(Assembly) });
            foreach (var asm in removedAsms)
            {
                try { tableRemove?.Invoke(table, new object[] { asm }); } catch { }
            }
        }
        finally
        {
            if (sync != null)
                Monitor.Exit(sync);
        }
        ForgetKeysharpCollectibleCaches();
        _lastReclaimSkip = "";
        Interlocked.Increment(ref _evalReclaims);
        return true;
    }

    static object BuildPrunedState(object state, Array oldInstances, int before, List<object> removed,
                                   HashSet<Assembly> removedAsms, HashSet<Type> removedTypes)
    {
        var st = state.GetType();
        var newState = Activator.CreateInstance(st, true);
        var keptInstances = PrefixArray(oldInstances, before);
        var byProgram = PropGet(state, "ByProgram") as IDictionary;
        var canonical = PropGet(state, "CanonicalModules") as IDictionary;
        var moduleNames = PropGet(state, "ModuleNames") as IDictionary;
        var files = PropGet(state, "Files") as Array;
        var sourceFiles = PropGet(state, "SourceFiles") as string[];
        var sourceIndices = PropGet(state, "SourceFileIndices") as int[];
        var moduleTypes = PropGet(state, "ModuleTypes") as Type[];
        if (byProgram == null || canonical == null || moduleNames == null || files == null
            || sourceFiles == null || sourceIndices == null || moduleTypes == null)
            throw new InvalidOperationException("registry state fields missing");
        int keptFiles = Convert.ToInt32(GetField(removed[0], "FileBase"));
        if (keptFiles < 0 || keptFiles > files.Length || keptFiles > sourceFiles.Length || keptFiles > sourceIndices.Length)
            throw new InvalidOperationException("file base out of range");
        var removedSet = new HashSet<object>(ReferenceEqualityComparer.Instance);
        foreach (var r in removed)
            removedSet.Add(r);
        var newByProgram = RebuildDict(byProgram, (k, v) =>
            removedSet.Contains(v) || (k is Type kt && removedAsms.Contains(kt.Assembly)));
        var newCanonical = RebuildDict(canonical, (k, v) =>
            (k is Type kt && (removedAsms.Contains(kt.Assembly) || removedTypes.Contains(kt)))
            || (v is Type vt && removedTypes.Contains(vt)));
        var newModuleNames = RebuildDict(moduleNames, (k, v) =>
            k is Type kt && (removedAsms.Contains(kt.Assembly) || removedTypes.Contains(kt)));
        var keptModuleTypes = new List<object>();
        foreach (var t in moduleTypes)
            if (t != null && !removedAsms.Contains(t.Assembly) && !removedTypes.Contains(t))
                keptModuleTypes.Add(t);
        PropSet(newState, "Instances", keptInstances);
        PropSet(newState, "ByProgram", newByProgram);
        PropSet(newState, "CanonicalModules", newCanonical);
        PropSet(newState, "ModuleNames", newModuleNames);
        PropSet(newState, "Files", PrefixArray(files, keptFiles));
        PropSet(newState, "SourceFiles", sourceFiles.Take(keptFiles).ToArray());
        PropSet(newState, "SourceFileIndices", sourceIndices.Take(keptFiles).ToArray());
        PropSet(newState, "ModuleTypes", ListToArray(typeof(Type), keptModuleTypes));
        PropSet(newState, "ApplicationAhk", PropGet(state, "ApplicationAhk"));
        return newState;
    }

    static bool TryPruneGraph(object graph, int before, out object pruned)
    {
        pruned = null;
        try
        {
            var gtype = graph.GetType();
            var instArr = PropGet(graph, "Instances") as Array;
            var unitArr = PropGet(graph, "Units") as Array;
            var sched = PropGet(graph, "Schedule");
            var app = PropGet(graph, "Application");
            var assets = PropGet(graph, "AssetScopes");
            var mergedProp = gtype.GetProperty("Merged", AnyMember);
            var mergedArr = PropGet(graph, "Merged") as Array;
            var ifacesProp = gtype.GetProperty("Interfaces", AnyMember);
            if (instArr == null || unitArr == null || sched == null || app == null || instArr.Length <= before)
                return false;
            for (int i = 0; i < before; i++)
            {
                var inst = instArr.GetValue(i);
                if (inst == null)
                    return false;
                if (PropGet(inst, "Bindings") is int[] bindings)
                    foreach (var idx in bindings)
                        if (idx < 0 || idx >= before)
                            return false;
            }
            for (int i = before; i < instArr.Length; i++)
            {
                var inst = instArr.GetValue(i);
                if (inst == null)
                    return false;
                if (PropGet(inst, "AssetScope") is int scope && scope >= 0)
                    return false;
            }
            var keptCodeIds = new HashSet<string>(StringComparer.Ordinal);
            for (int i = 0; i < before; i++)
            {
                var cid = PropGet(instArr.GetValue(i), "CodeId") as string;
                if (cid == null)
                    return false;
                keptCodeIds.Add(cid);
            }
            var mergedType = mergedProp?.PropertyType.GetElementType() ?? typeof(object);
            var keptMerged = new List<object>();
            foreach (var m in mergedArr ?? Array.Empty<object>())
            {
                if (m == null)
                    continue;
                var idxs = PropGet(m, "Instances") as int[];
                bool hasKept = false, hasRemoved = false;
                foreach (var idx in idxs ?? Array.Empty<int>())
                {
                    if (idx < before) hasKept = true;
                    else hasRemoved = true;
                }
                if (hasKept && hasRemoved)
                    return false;
                if (hasKept)
                {
                    keptMerged.Add(m);
                    if (PropGet(m, "CodeId") is string mcid)
                        keptCodeIds.Add(mcid);
                }
            }
            var unitType = unitArr.GetType().GetElementType();
            var keptUnits = new List<object>();
            var keptUnitIds = new HashSet<string>(StringComparer.Ordinal);
            foreach (var u in unitArr)
            {
                if (u == null)
                    continue;
                var desc = PropGet(u, "Descriptor");
                var cid = desc == null ? null : PropGet(desc, "CodeId") as string;
                if (cid != null && keptCodeIds.Contains(cid))
                {
                    keptUnits.Add(u);
                    keptUnitIds.Add(cid);
                }
            }
            foreach (var cid in keptCodeIds)
                if (!keptUnitIds.Contains(cid))
                    return false;
            var stype = sched.GetType();
            if (RefIndex(PropGet(sched, "Entry")) >= before)
                return false;
            if (PropGet(sched, "Ahk") is { } ahk && RefIndex(ahk) >= before)
                return false;
            Array FilterRefs(object arr, Type propType)
            {
                var el = propType.GetElementType() ?? typeof(object);
                var list = new List<object>();
                if (arr is Array a)
                    foreach (var x in a)
                        if (x != null && RefIndex(x) < before)
                            list.Add(x);
                return ListToArray(el, list);
            }
            var newSched = Activator.CreateInstance(stype, true);
            foreach (var name in new[] { "Entry", "Ahk", "Startup", "Declarations", "AutoExecute", "ScriptThread" })
            {
                var p = stype.GetProperty(name, AnyMember);
                if (p == null)
                    continue;
                object val = PropGet(sched, name);
                if (name is "Startup" or "Declarations" or "AutoExecute" or "ScriptThread")
                    val = FilterRefs(val, p.PropertyType);
                p.SetValue(newSched, val);
            }
            var newGraph = Activator.CreateInstance(gtype, true);
            gtype.GetProperty("Units", AnyMember).SetValue(newGraph, ListToArray(unitType, keptUnits));
            gtype.GetProperty("Instances", AnyMember).SetValue(newGraph, PrefixArray(instArr, before));
            gtype.GetProperty("Schedule", AnyMember).SetValue(newGraph, newSched);
            gtype.GetProperty("Application", AnyMember).SetValue(newGraph, app);
            if (assets != null)
                gtype.GetProperty("AssetScopes", AnyMember)?.SetValue(newGraph, assets);
            var mergedOut = ListToArray(mergedType, keptMerged);
            mergedProp?.SetValue(newGraph, mergedOut);
            if (ifacesProp != null && ifacesProp.CanWrite)
                ifacesProp.SetValue(newGraph, ifacesProp.GetValue(graph));
            pruned = newGraph;
            return true;
        }
        catch
        {
            pruned = null;
            return false;
        }
    }

    static void RemoveMatchingDictKeys(object dict, Func<object, bool> shouldDrop)
    {
        if (dict is not IDictionary d)
            return;
        try
        {
            var drop = new List<object>();
            foreach (DictionaryEntry e in d)
                if (e.Key != null && shouldDrop(e.Key))
                    drop.Add(e.Key);
            foreach (var k in drop)
                d.Remove(k);
        }
        catch { }
    }

    static void RemoveMatchingDictValues(object dict, Func<object, bool> shouldDropValue)
    {
        if (dict is not IDictionary d)
            return;
        try
        {
            var drop = new List<object>();
            foreach (DictionaryEntry e in d)
                if (e.Value != null && shouldDropValue(e.Value))
                    drop.Add(e.Key);
            foreach (var k in drop)
                d.Remove(k);
        }
        catch { }
    }

    static void ForgetKeysharpCollectibleCaches()
    {
        if (_core == null)
            return;
        foreach (var typeName in new[]
        {
            "Keysharp.Internals.Invoke.MethodPropertyHolder",
            "Keysharp.Internals.Invoke.FastCtor",
            "Keysharp.Runtime.ModuleData",
            "Keysharp.Builtins.TypeResolver",
        })
        {
            try
            {
                _core.GetType(typeName)
                    ?.GetMethod("ForgetCollectible", BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic)
                    ?.Invoke(null, null);
            }
            catch { }
        }
    }

    static void RemoveModuleNames(object s, Type canonical, List<string> names)
    {
        if (canonical == null || names.Count == 0)
            return;
        try
        {
            var vars = Member(s, "Vars");
            if (vars == null)
                return;
            var modules = GetField(vars, "modules") as IDictionary;
            if (modules == null || !modules.Contains(canonical))
                return;
            var scope = modules[canonical];
            var namesObj = GetField(scope, "names");
            if (namesObj == null)
                return;
            var varsDict = GetField(namesObj, "Variables") as IDictionary;
            var imported = GetField(namesObj, "Imported");
            var rm = imported?.GetType().GetMethod("Remove", new[] { typeof(string) });
            var dropSet = new HashSet<string>(names, StringComparer.OrdinalIgnoreCase);
            foreach (var name in names)
            {
                varsDict?.Remove(name);
                rm?.Invoke(imported, new object[] { name });
            }
            if (GetField(namesObj, "OriginalFields") is Array origFields)
            {
                var elemType = origFields.GetType().GetElementType();
                var kept = new List<object>(origFields.Length);
                foreach (var entry in origFields)
                {
                    if (PropGet(entry, "Key") is string ek && dropSet.Contains(ek))
                        continue;
                    kept.Add(entry);
                }
                if (kept.Count != origFields.Length && elemType != null)
                    SetField(namesObj, "OriginalFields", ListToArray(elemType, kept));
            }
        }
        catch { }
    }

    // The reopened __Main thunk is a static FN_ method on a freshly loaded nested type
    // (KS_Reopened_N); scan the loaded assemblies for it. Keysharp canonicalises the
    // function name's case, so the match is case-insensitive. Newest assembly first: the
    // thunk is always in the most recently loaded one, so this stays cheap as units grow.
    static MethodInfo FindThunkInAssemblies(IEnumerable<Assembly> asms, string fn)
    {
        if (asms == null)
            return null;
        string target = "FN_" + fn;
        const BindingFlags flags = BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.IgnoreCase;
        foreach (var asm in asms.Reverse())
        {
            Type[] types;
            try { types = asm.GetTypes(); }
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

    static MethodInfo FindThunk(string fn) =>
        FindThunkInAssemblies(AppDomain.CurrentDomain.GetAssemblies(), fn);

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
        DrainPendingUnloads();
        d["evalReclaims"] = Interlocked.Read(ref _evalReclaims);
        d["evalKept"] = Interlocked.Read(ref _evalKeeps);
        d["evalUnloaded"] = Interlocked.Read(ref _evalUnloaded);
        if (!string.IsNullOrEmpty(_lastEvalAlcDiag))
            d["evalAlcDiag"] = _lastEvalAlcDiag;
        if (!string.IsNullOrEmpty(_lastReclaimSkip))
            d["evalLastSkipped"] = _lastReclaimSkip;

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
                            // script-facing name, as the AHK symbols list does. Runtime-imported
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
