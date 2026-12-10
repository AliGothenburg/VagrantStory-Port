// LiveSplit auto splitter for the Vagrant Story native port (Windows).
//
// Load it in LiveSplit: Edit Layout -> + -> Control -> Scriptable Auto Splitter, choose this file,
// and set "Compare Against" to Game Time. It gives the game's own play time (in-game time) and
// resets when the play time goes back to zero (a new game).
//
// The port keeps a small block in VagrantStory.exe that says where the PS1 RAM is (see
// g_livesplit in tools/vs_host.cpp). Works with the European (SLES-02754) and US (SLUS-01040)
// releases; splits for bosses / rooms are not added yet.
//
// Play time: bytes frames, seconds, minutes, hours. EU 0x800615EC (frames count to 50),
// US 0x80061074 (frames count to 60); both read from the game's play time counting function.

state("VagrantStory") {}

startup {
    refreshRate = 30;
    vars.Ram = IntPtr.Zero;
    vars.Disc = "";
    vars.PlayTime = TimeSpan.Zero;
}

init {
    // "VSPORT-LSPLIT-1\0"
    var target = new SigScanTarget(0, "56 53 50 4F 52 54 2D 4C 53 50 4C 49 54 2D 31 00");
    var scanner = new SignatureScanner(game, modules.First().BaseAddress, modules.First().ModuleMemorySize);
    vars.Info = scanner.Scan(target);
    if (vars.Info == IntPtr.Zero) throw new Exception("Port block not found yet");
}

update {
    vars.Ram = (IntPtr)memory.ReadValue<long>((IntPtr)vars.Info + 16);
    vars.Disc = memory.ReadString((IntPtr)vars.Info + 32, 16) ?? "";
    int at, fps;
    if (vars.Disc == "SLES-02754")      { at = 0x615EC; fps = 50; }
    else if (vars.Disc == "SLUS-01040") { at = 0x61074; fps = 60; }
    else return false; // Disc not started, or another release
    if (vars.Ram == IntPtr.Zero) return false;
    var t = memory.ReadBytes((IntPtr)vars.Ram + at, 4);
    vars.PlayTime = new TimeSpan(0, t[3], t[2], t[1], t[0] * 1000 / fps);
}

start {
    return vars.PlayTime > TimeSpan.Zero && vars.PlayTime < TimeSpan.FromSeconds(2);
}

reset {
    return vars.PlayTime == TimeSpan.Zero;
}

isLoading {
    return true; // Game time comes from gameTime below
}

gameTime {
    return vars.PlayTime;
}
