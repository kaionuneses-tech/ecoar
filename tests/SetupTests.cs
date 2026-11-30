using Xunit;

namespace Ecoar.Tests;

public class SetupTests
{
    private const string Sfx = Setup.SfxClsid;
    private const string Mfx = Setup.MfxClsid;
    private const string WinSfx = "{62dc1a93-ae24-464c-a43e-452f824c4250}";   // Windows' built-in effects
    private const string WinMfx = "{637c490d-eee3-4c0a-973f-371958802da2}";
    private const string Default = "{C18E2F7E-933D-4965-B7D1-1EEF228D2AF3}";
    private const string Raw = "{9E90EA20-B493-4FD1-A1A8-7E1361A956CF}";

    private static Dictionary<string, object?> Fx(params (string Name, object Value)[] values)
    {
        var d = new Dictionary<string, object?>(StringComparer.OrdinalIgnoreCase);
        foreach (var (n, v) in values) d[n] = v;
        return d;
    }

    /// <summary>Applies a plan to a copy of the values, like the real installer does to the registry.</summary>
    private static Dictionary<string, object?> Apply(Dictionary<string, object?> fx, IReadOnlyList<RegOp> plan)
    {
        var r = new Dictionary<string, object?>(fx, StringComparer.OrdinalIgnoreCase);
        foreach (var op in plan)
            if (op.Value is null) r.Remove(op.Name); else r[op.Name] = op.Value;
        return r;
    }

    private static void AssertSame(Dictionary<string, object?> expected, Dictionary<string, object?> actual)
    {
        Assert.Equal(expected.Keys.OrderBy(k => k, StringComparer.OrdinalIgnoreCase), actual.Keys.OrderBy(k => k, StringComparer.OrdinalIgnoreCase), StringComparer.OrdinalIgnoreCase);
        foreach (var (k, v) in expected)
            Assert.Equal(v is string[] a ? string.Join("|", a) : v, actual[k] is string[] b ? string.Join("|", b) : actual[k]);
    }

    private static readonly Dictionary<string, object?> WindowsEffects = Fx(
        (Setup.SfxValueName, WinSfx), (Setup.ModesValueName, new[] { Default }),
        (Setup.MfxValueName, WinMfx), (Setup.MfxModesValueName, new[] { Default }),
        ("{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},3", "{5860E1C5-F95C-4a7a-8EC8-8AEF24F379A1}"));

    [Fact]
    public void Empty_mic_gets_sfx_default_and_mfx_raw()
    {
        var after = Apply(Fx(), Setup.PlanInstall(Fx()));
        AssertSame(Fx((Setup.SfxValueName, Sfx), (Setup.ModesValueName, new[] { Default }),
                      (Setup.MfxValueName, Mfx), (Setup.MfxModesValueName, new[] { Raw })), after);
    }

    [Fact]
    public void Windows_effects_are_chained_not_refused()
    {
        var after = Apply(WindowsEffects, Setup.PlanInstall(WindowsEffects));
        Assert.Equal(Sfx, after[Setup.SfxValueName]);
        Assert.Equal(Mfx, after[Setup.MfxValueName]);
        Assert.Equal(WinSfx, after[Setup.ChainSfxName]);                        // original saved for the APO to load
        Assert.Equal(WinMfx, after[Setup.ChainMfxName]);
        Assert.Equal(new[] { Default }, (string[])after[Setup.ModesValueName]!);         // SFX modes untouched
        Assert.Equal(new[] { Default, Raw }, (string[])after[Setup.MfxModesValueName]!);  // RAW added for Discord
        Assert.Equal("{5860E1C5-F95C-4a7a-8EC8-8AEF24F379A1}", after["{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},3"]);
    }

    [Fact]
    public void Uninstall_restores_windows_effects_exactly()
    {
        var installed = Apply(WindowsEffects, Setup.PlanInstall(WindowsEffects));
        AssertSame(WindowsEffects, Apply(installed, Setup.PlanUninstall(installed)));
    }

    [Fact]
    public void Uninstall_of_empty_mic_leaves_it_empty()
    {
        var installed = Apply(Fx(), Setup.PlanInstall(Fx()));
        AssertSame(Fx(), Apply(installed, Setup.PlanUninstall(installed)));
    }

    [Fact]
    public void Chained_mfx_without_modes_list_keeps_default_and_restores_absence()
    {
        var original = Fx((Setup.MfxValueName, WinMfx));
        var installed = Apply(original, Setup.PlanInstall(original));
        Assert.Equal(new[] { Default, Raw }, (string[])installed[Setup.MfxModesValueName]!);
        AssertSame(original, Apply(installed, Setup.PlanUninstall(installed)));
    }

    [Fact]
    public void Install_twice_changes_nothing_the_second_time()
    {
        var once = Apply(WindowsEffects, Setup.PlanInstall(WindowsEffects));
        Assert.Empty(Setup.PlanInstall(once));
    }

    [Fact]
    public void Upgrade_from_1_0_4_moves_mfx_to_its_own_class()
    {
        // 1.0.4 used the SFX class in both slots, SFX modes [DEFAULT], MFX modes [RAW].
        var v104 = Fx((Setup.SfxValueName, Sfx), (Setup.ModesValueName, new[] { Default }),
                      (Setup.MfxValueName, Sfx), (Setup.MfxModesValueName, new[] { Raw }));
        var after = Apply(v104, Setup.PlanInstall(v104));
        Assert.Equal(Mfx, after[Setup.MfxValueName]);
        Assert.False(after.ContainsKey(Setup.ChainMfxName));   // our own old class is not "an original effect"
        AssertSame(Fx(), Apply(after, Setup.PlanUninstall(after)));
    }

    [Fact]
    public void Uninstall_of_older_versions_cleans_up()
    {
        var v102 = Fx((Setup.SfxValueName, Sfx), (Setup.ModesValueName, new[] { Default, Raw }));
        AssertSame(Fx(), Apply(v102, Setup.PlanUninstall(v102)));
    }

    [Fact]
    public void Uninstall_never_touches_a_mic_without_ecoar()
    {
        Assert.Empty(Setup.PlanUninstall(WindowsEffects));
    }
}
