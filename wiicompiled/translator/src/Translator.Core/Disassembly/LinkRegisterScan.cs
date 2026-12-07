using System;

namespace Translator.Core.Disassembly;

/// <summary>
/// Raw-word checks of what code reached by a <c>bl</c> does with the lr it copies out (code variants' hook bodies,
/// where a Gecko code list mixes subroutines with "bl over data, then mflr" address fetches).
/// </summary>
public static class LinkRegisterScan
{
    /// <summary>
    /// Whether the lr that the <c>mflr rD</c> at <paramref name="mflrAt"/> copied goes back into lr: along the straight
    /// line after it (conditional branches fall through, calls come back), an <c>mtlr rD</c> comes before the code
    /// leaves (b, blr, bctr) and before <c>rD</c> takes another mflr. That is a subroutine keeping its return address in
    /// a register across its own calls instead of on the stack: Project+'s All-Star Versus fighter pick at 0x805557F0
    /// ("mflr r8; mtctr r27; li r3,0x36; bctrl; mtlr r8; ... blr"), reached by a bl from its hook in the Special Versus
    /// setup (0x806DEE98). Code that takes lr as a data address reads through the register and never puts it back.
    /// </summary>
    public static bool RestoresLinkFrom(Func<uint, uint> word, uint mflrAt, uint rd, int maxInstructions = 64)
    {
        var mtlr = 0x7C0803A6u | (rd << 21);
        var mflr = 0x7C0802A6u | (rd << 21);
        for (var (at, steps) = (mflrAt + 4, 0); steps < maxInstructions; at += 4, steps++)
        {
            var w = word(at);
            if (w == mtlr) return true;
            if (w == mflr) return false;
            var primary = w >> 26;
            if (primary == 18 && (w & 1) == 0) return false;                       // b (no link): leaves the line
            if (primary == 19 && (w & 1) == 0 && ((w >> 1) & 0x3FF) is 16 or 528 &&
                ((w >> 21) & 0x14) == 0x14) return false;                         // blr, bctr (branch always)
            if (primary == 19 && ((w >> 1) & 0x3FF) == 50) return false;           // rfi
        }
        return false;
    }
}
