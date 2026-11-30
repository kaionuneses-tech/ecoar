using System.Diagnostics;
using System.Security.Principal;
using System.ServiceProcess;
using Microsoft.Win32;

namespace Ecoar;

/// <summary>One FxProperties change; a null Value deletes the value.</summary>
public sealed record RegOp(string Name, object? Value);

/// <summary>
/// Installs/uninstalls EcoarApo.dll on one microphone (needs admin): as the stream effect (SFX) for
/// DEFAULT-mode captures and as the mode effect (MFX) for RAW captures. Each stream passes it once.
/// An effect already in a slot (e.g. Windows' built-in effects) is chained: its CLSID is saved and
/// EcoarApo.dll runs it inside itself; uninstall puts everything back exactly.
/// </summary>
public static class Setup
{
    public const string SfxClsid = "{5E0C2A91-3B7D-4C6E-9F18-A2D4B6C8E0F1}";
    public const string MfxClsid = "{7A1D3C55-2B6E-4F80-9C1A-5D2E8F4B6A13}";
    public const string DefaultMode = "{C18E2F7E-933D-4965-B7D1-1EEF228D2AF3}";
    public const string RawMode = "{9E90EA20-B493-4FD1-A1A8-7E1361A956CF}";
    public const string SfxValueName = "{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},5";
    public const string ModesValueName = "{d3993a3f-99c2-4402-b5ec-a92a0367664b},5";
    public const string MfxValueName = "{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},6";
    public const string MfxModesValueName = "{d3993a3f-99c2-4402-b5ec-a92a0367664b},6";
    // Ecoar's own FxProperties keys (EcoarApo.cpp reads ,5 and ,6 to load the chained effect).
    private const string ChainGuid = "{8c3e5a3e-1e8b-4b54-9f7a-3c1f0e7a5c01}";
    public const string ChainSfxName = ChainGuid + ",5";
    public const string ChainMfxName = ChainGuid + ",6";
    public const string ChainMfxModesName = ChainGuid + ",16";   // MFX modes list before Ecoar changed it
    private const string NameProp = "{a45c254e-df1c-4efd-8020-67d146a850e0},2";
    private const string CaptureKey = @"SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\Capture";
    private const string InstallDir = @"C:\Program Files\Ecoar";
    private const string DataDir = @"C:\ProgramData\Ecoar";
    private const string DllName = "EcoarApo.dll";

    private static bool Is(object? v, string clsid) => v is string s && s.Equals(clsid, StringComparison.OrdinalIgnoreCase);

    /// <summary>Either Ecoar class (Ecoar 1.0.4 and older put the SFX class in the MFX slot too).</summary>
    private static bool IsOurs(object? v) => Is(v, SfxClsid) || Is(v, MfxClsid);

    private static bool SameModes(object? v, params string[] list) =>
        v is string[] a && a.Length == list.Length && a.Zip(list).All(p => p.First.Equals(p.Second, StringComparison.OrdinalIgnoreCase));

    /// <summary>SFX modes lists Ecoar ever wrote by itself.</summary>
    private static bool IsOurSfxModes(object? v) => SameModes(v, DefaultMode) || SameModes(v, DefaultMode, RawMode);

    private static bool HasMode(object? v, string mode) =>
        v is string[] a && a.Any(m => m.Equals(mode, StringComparison.OrdinalIgnoreCase));

    private static object? Get(IReadOnlyDictionary<string, object?> fx, string name) => fx.TryGetValue(name, out var v) ? v : null;

    public static IReadOnlyList<RegOp> PlanInstall(IReadOnlyDictionary<string, object?> fx)
    {
        var plan = new List<RegOp>();

        // Stream slot (SFX): DEFAULT-mode captures.
        object? sfx = Get(fx, SfxValueName), sfxModes = Get(fx, ModesValueName);
        if (!IsOurs(sfx))
        {
            if (sfx is not null) plan.Add(new RegOp(ChainSfxName, sfx));   // keep the original running inside Ecoar
            plan.Add(new RegOp(SfxValueName, SfxClsid));
        }
        bool sfxChained = sfx is not null && !IsOurs(sfx) || Get(fx, ChainSfxName) is not null;
        if (!sfxChained && (sfxModes is null || IsOurSfxModes(sfxModes) && !SameModes(sfxModes, DefaultMode)))
            plan.Add(new RegOp(ModesValueName, new[] { DefaultMode }));

        // Mode slot (MFX): RAW-mode captures (Discord).
        object? mfx = Get(fx, MfxValueName), mfxModes = Get(fx, MfxModesValueName);
        if (!IsOurs(mfx) && mfx is not null) plan.Add(new RegOp(ChainMfxName, mfx));
        if (!Is(mfx, MfxClsid)) plan.Add(new RegOp(MfxValueName, MfxClsid));
        if (!HasMode(mfxModes, RawMode))
        {
            if (mfxModes is string[] old) plan.Add(new RegOp(ChainMfxModesName, old));   // restored on uninstall
            // A chained effect with no modes list ran in DEFAULT; keep it there and add RAW.
            string[] baseModes = mfxModes as string[] ?? (mfx is not null && !IsOurs(mfx) ? new[] { DefaultMode } : Array.Empty<string>());
            plan.Add(new RegOp(MfxModesValueName, baseModes.Append(RawMode).ToArray()));
        }
        return plan;
    }

    public static IReadOnlyList<RegOp> PlanUninstall(IReadOnlyDictionary<string, object?> fx)
    {
        var plan = new List<RegOp>();
        if (IsOurs(Get(fx, SfxValueName)))
        {
            if (Get(fx, ChainSfxName) is { } original)
            {
                plan.Add(new RegOp(SfxValueName, original));
                plan.Add(new RegOp(ChainSfxName, null));
            }
            else
            {
                plan.Add(new RegOp(SfxValueName, null));
                if (IsOurSfxModes(Get(fx, ModesValueName))) plan.Add(new RegOp(ModesValueName, null));
            }
        }
        if (IsOurs(Get(fx, MfxValueName)))
        {
            object? original = Get(fx, ChainMfxName);
            plan.Add(new RegOp(MfxValueName, original));
            if (original is not null) plan.Add(new RegOp(ChainMfxName, null));
            object? oldModes = Get(fx, ChainMfxModesName);
            plan.Add(new RegOp(MfxModesValueName, oldModes));   // Ecoar wrote the current list
            if (oldModes is not null) plan.Add(new RegOp(ChainMfxModesName, null));
        }
        return plan;
    }

    public static IReadOnlyList<(string Id, string Name)> ActiveCaptureEndpoints()
    {
        var list = new List<(string, string)>();
        using var root = OpenHklm().OpenSubKey(CaptureKey);
        if (root is null) return list;
        foreach (string id in root.GetSubKeyNames())
        {
            using var ep = root.OpenSubKey(id);
            if (ep?.GetValue("DeviceState") is not int state || state != 1) continue;
            using var props = ep.OpenSubKey("Properties");
            list.Add((id, props?.GetValue(NameProp) as string ?? id));
        }
        return list;
    }

    /// <summary>True when the endpoint's FxProperties already points at our APO.</summary>
    public static bool IsInstalledOn(string endpointId)
    {
        using var fx = OpenHklm().OpenSubKey($@"{CaptureKey}\{endpointId}\FxProperties");
        return IsOurs(fx?.GetValue(SfxValueName));
    }

    /// <summary>Handles --setup &lt;endpointId&gt; and --uninstall. Returns a process exit code.</summary>
    public static int Run(string[] args)
    {
        if (!IsAdmin()) return RelaunchElevated(args);
        try
        {
            if (args[0] == "--setup" && args.Length >= 2) return Install(args[1]);
            if (args[0] == "--uninstall") return Uninstall();
            return 64;
        }
        catch (Exception e)
        {
            MessageBox.Show(e.Message, "Ecoar", MessageBoxButtons.OK, MessageBoxIcon.Error);
            TryStartAudio();
            return 1;
        }
    }

    private static int Install(string endpointId)
    {
        string fxPath = $@"{CaptureKey}\{endpointId}\FxProperties";
        using var fx = OpenFxForValues(fxPath) ?? OpenHklm().CreateSubKey(fxPath, writable: true);
        var plan = PlanInstall(ReadValues(fx));

        string backupDir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "Ecoar");
        Directory.CreateDirectory(backupDir);
        string backup = Path.Combine(backupDir, $"backup-{endpointId}-{DateTime.Now:yyyyMMdd-HHmmss}.reg");
        RunTool("reg.exe", $"export \"HKLM\\{CaptureKey}\\{endpointId}\" \"{backup}\" /y");

        Directory.CreateDirectory(DataDir);
        foreach (string sid in new[] { "*S-1-5-19", "*S-1-5-12", "*S-1-15-2-1", "*S-1-5-4" })
            RunTool("icacls.exe", $"\"{DataDir}\" /grant \"{sid}:(OI)(CI)M\"");

        StopAudio();   // audiodg may hold the old DLL
        Directory.CreateDirectory(InstallDir);
        File.Copy(Path.Combine(AppContext.BaseDirectory, DllName), Path.Combine(InstallDir, DllName), overwrite: true);
        RunTool("regsvr32.exe", $"/s \"{Path.Combine(InstallDir, DllName)}\"");

        ApplyPlan(fx, plan);
        StartAudio();
        return 0;
    }

    private static int Uninstall()
    {
        using (var root = OpenHklm().OpenSubKey(CaptureKey))
        {
            foreach (string id in root?.GetSubKeyNames() ?? Array.Empty<string>())
            {
                // Many endpoints' FxProperties deny write even to admins: read first, open writable only where it is ours.
                string path = $@"{CaptureKey}\{id}\FxProperties";
                IReadOnlyList<RegOp> plan;
                using (var ro = OpenHklm().OpenSubKey(path))
                {
                    if (ro is null) continue;
                    plan = PlanUninstall(ReadValues(ro));
                }
                if (plan.Count == 0) continue;
                using var fx = OpenFxForValues(path)!;
                ApplyPlan(fx, plan);
            }
        }
        StopAudio();
        string dll = Path.Combine(InstallDir, DllName);
        if (File.Exists(dll)) RunTool("regsvr32.exe", $"/u /s \"{dll}\"");
        if (Directory.Exists(InstallDir)) Directory.Delete(InstallDir, true);
        StartAudio();
        if (Directory.Exists(DataDir)) Directory.Delete(DataDir, true);
        return 0;
    }

    private static void ApplyPlan(RegistryKey fx, IReadOnlyList<RegOp> plan)
    {
        foreach (var op in plan)
        {
            if (op.Value is null) fx.DeleteValue(op.Name, throwOnMissingValue: false);
            else if (op.Value is string[] list) fx.SetValue(op.Name, list, RegistryValueKind.MultiString);
            else fx.SetValue(op.Name, op.Value, RegistryValueKind.String);
        }
    }

    private static Dictionary<string, object?> ReadValues(RegistryKey key)
    {
        var d = new Dictionary<string, object?>(StringComparer.OrdinalIgnoreCase);
        foreach (string name in key.GetValueNames()) d[name] = key.GetValue(name);
        return d;
    }

    private static RegistryKey OpenHklm() => RegistryKey.OpenBaseKey(RegistryHive.LocalMachine, RegistryView.Registry64);

    /// <summary>Many mics' FxProperties grant admins only SetValue+ReadKey; asking for full write access is denied.</summary>
    private static RegistryKey? OpenFxForValues(string path) =>
        OpenHklm().OpenSubKey(path, RegistryKeyPermissionCheck.ReadWriteSubTree,
            System.Security.AccessControl.RegistryRights.SetValue | System.Security.AccessControl.RegistryRights.ReadKey);

    private static bool IsAdmin() => new WindowsPrincipal(WindowsIdentity.GetCurrent()).IsInRole(WindowsBuiltInRole.Administrator);

    private static int RelaunchElevated(string[] args)
    {
        try
        {
            var p = Process.Start(new ProcessStartInfo(Environment.ProcessPath!, string.Join(' ', args.Select(a => $"\"{a}\"")))
            {
                UseShellExecute = true,
                Verb = "runas",
            });
            p!.WaitForExit();
            return p.ExitCode;
        }
        catch (System.ComponentModel.Win32Exception)
        {
            return 5;   // user declined UAC
        }
    }

    private static void RunTool(string exe, string arguments)
    {
        using var p = Process.Start(new ProcessStartInfo(exe, arguments) { CreateNoWindow = true, UseShellExecute = false })!;
        p.WaitForExit();
        if (p.ExitCode != 0) throw new InvalidOperationException($"{exe} {arguments} falhou (código {p.ExitCode}).");
    }

    private static void StopAudio()
    {
        using var sc = new ServiceController("audiosrv");
        if (sc.Status != ServiceControllerStatus.Stopped)
        {
            sc.Stop();
            sc.WaitForStatus(ServiceControllerStatus.Stopped, TimeSpan.FromSeconds(20));
        }
    }

    private static void StartAudio()
    {
        using var sc = new ServiceController("audiosrv");
        if (sc.Status != ServiceControllerStatus.Running)
        {
            sc.Start();
            sc.WaitForStatus(ServiceControllerStatus.Running, TimeSpan.FromSeconds(20));
        }
    }

    private static void TryStartAudio()
    {
        try { StartAudio(); } catch { /* best effort after a failed setup */ }
    }
}
