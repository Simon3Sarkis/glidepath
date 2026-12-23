using System.IO;

namespace GlidepathManager.Services;

// An antivirus can take Glidepath's DLL away: a file in a game's folder with the name of a Windows file (winmm.dll, version.dll)
// and no digital signature looks like a trick malware uses. The player has to be told, or the game just runs without Glidepath.
public static class AntivirusService
{
    const int VirusInfected = unchecked((int)0x800700E1), VirusDeleted = unchecked((int)0x800700E2);

    /// <summary>Windows refused the file because an antivirus objects to it.</summary>
    public static bool Blocked(Exception ex) => ex is IOException && ex.HResult is (VirusInfected or VirusDeleted);

    /// <summary>The file is there, but an antivirus lets nobody read it.</summary>
    public static bool IsBlocked(string path)
    {
        try { Touch(path); return false; }
        catch (Exception ex) { return Blocked(ex); }
    }

    /// <summary>For tools/tunetest: plays the antivirus.</summary>
    public static Action<string>? Pretend { get; set; }

    /// <summary>Opens the file, so an antivirus that objects does it now and not when the game starts.</summary>
    public static void Touch(string path)
    {
        Pretend?.Invoke(path);
        using var f = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
        f.ReadByte();
    }

    /// <summary>What the player is told; keepsOld = the game still has the Glidepath it had before.</summary>
    public static IOException Error(string file, bool keepsOld = false) => new(keepsOld
        ? $"Your antivirus blocked Glidepath's file ({file}), so this game keeps the version it had.\n\nIt's a false alarm: Glidepath loads under the name of a Windows file, as some malware does, and it has no digital signature yet. If you trust it, allow the file in your antivirus (in Windows Security: Protection history), then try again."
        : $"Your antivirus took Glidepath's file ({file}) away, so it isn't in the game.\n\nIt's a false alarm: Glidepath loads under the name of a Windows file, as some malware does, and it has no digital signature yet. If you trust it, allow the file in your antivirus (in Windows Security: Protection history), then install again.",
        VirusInfected);
}
