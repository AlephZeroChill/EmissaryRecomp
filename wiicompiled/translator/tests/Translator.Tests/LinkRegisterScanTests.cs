using System.Buffers.Binary;
using System.Linq;
using Translator.Core.Disassembly;
using Translator.Core.Loading;
using Xunit;

namespace Translator.Tests;

/// <summary>
/// Bug #511 (Brawl Online): a code variant's hook body calls a subroutine in the same code list that keeps its return
/// address in a register across its own call (Project+'s All-Star Versus fighter pick, 0x805557F0: "mflr r8; ... bctrl;
/// mtlr r8; ... blr"). Taken for the "bl over data, then mflr" idiom, the bl became a jump and the subroutine's blr the
/// variant's own return.
/// </summary>
public class LinkRegisterScanTests
{
    const uint Function = 0x80001000;
    const uint Hook = 0x80550000;
    const uint PlusSubroutine = 0x80550100;
    const uint DataFetch = 0x80550200;

    static void Write(byte[] memory, uint address, uint word) =>
        BinaryPrimitives.WriteUInt32BigEndian(memory.AsSpan((int)(address - MemoryLayout.RamBase), 4), word);

    static uint Branch(uint from, uint to, bool link = false) =>
        0x48000000u | ((to - from) & 0x03FFFFFCu) | (link ? 1u : 0u);

    static (ProgramImage Image, byte[] Memory) Image(uint callee)
    {
        var memory = new byte[MemoryLayout.RamSize];
        Write(memory, Function, Branch(Function, Hook));             // b Hook (a C2 hook's branch)
        Write(memory, Function + 4, 0x4E800020);                      // blr
        Write(memory, Hook, 0x7F6802A6);                              // mflr r27
        Write(memory, Hook + 4, Branch(Hook + 4, callee, link: true)); // bl callee
        Write(memory, Hook + 8, 0x7F6803A6);                          // mtlr r27
        Write(memory, Hook + 12, Branch(Hook + 12, Function + 4));    // b back into the function

        // Project+'s 0x805557F0, shortened: lr in r8 across a call, then put back.
        Write(memory, PlusSubroutine, 0x9421FF9C);       // stwu r1, -0x64(r1)
        Write(memory, PlusSubroutine + 4, 0xBD210008);   // stmw r9, 8(r1)
        Write(memory, PlusSubroutine + 8, 0x3F608000);   // lis r27, 0x8000
        Write(memory, PlusSubroutine + 12, 0x637B2000);  // ori r27, r27, 0x2000
        Write(memory, PlusSubroutine + 16, 0x7D0802A6);  // mflr r8
        Write(memory, PlusSubroutine + 20, 0x7F6903A6);  // mtctr r27
        Write(memory, PlusSubroutine + 24, 0x38600036);  // li r3, 0x36
        Write(memory, PlusSubroutine + 28, 0x4E800421);  // bctrl
        Write(memory, PlusSubroutine + 32, 0x7D0803A6);  // mtlr r8
        Write(memory, PlusSubroutine + 36, 0xB9210008);  // lmw r9, 8(r1)
        Write(memory, PlusSubroutine + 40, 0x38210064);  // addi r1, r1, 0x64
        Write(memory, PlusSubroutine + 44, 0x7C721B78);  // mr r18, r3
        Write(memory, PlusSubroutine + 48, 0x4E800020);  // blr

        // "bl over data, then mflr": lr is the data's address.
        Write(memory, DataFetch, 0x7C6802A6);            // mflr r3
        Write(memory, DataFetch + 4, 0x80830000);        // lwz r4, 0(r3)
        Write(memory, DataFetch + 8, Branch(DataFetch + 8, Hook + 8));  // b back to the hook

        Write(memory, 0x80002000, 0x4E800020);           // the subroutine's callee: blr
        var image = new ProgramImage(memory, AddressRange.FromStartAndSize(MemoryLayout.RamBase, MemoryLayout.RamSize),
            AddressRange.FromStartAndSize(Function, 0x1004), default, "bug511");
        return (image, memory);
    }

    static PpcInstruction HookCall(uint callee)
    {
        var (image, _) = Image(callee);
        using var disassembler = new PpcDisassembler();
        var instructions = disassembler.DisassembleFunction(image, Function, maxBytes: 0x10,
            inlineCodeRegions: new[] { new AddressRange(Hook, Hook + 0x1000) });
        return instructions.Single(i => i.Address == Hook + 4);
    }

    [Fact]
    public void SubroutineKeepingLinkInRegisterStaysACall()
    {
        var call = HookCall(PlusSubroutine);
        Assert.Equal("bl", call.Mnemonic);
        Assert.True(call.IsCall);
    }

    [Fact]
    public void BlOverDataIsStillAJump()
    {
        var call = HookCall(DataFetch);
        Assert.Equal("bl_jump", call.Mnemonic);
        Assert.False(call.IsCall);
    }

    [Fact]
    public void RestoresLinkFromFollowsTheStraightLine()
    {
        var (_, memory) = Image(PlusSubroutine);
        uint Word(uint at) => BinaryPrimitives.ReadUInt32BigEndian(memory.AsSpan((int)(at - MemoryLayout.RamBase), 4));
        Assert.True(LinkRegisterScan.RestoresLinkFrom(Word, PlusSubroutine + 16, 8));
        Assert.False(LinkRegisterScan.RestoresLinkFrom(Word, PlusSubroutine + 16, 9));  // mtlr of another register
        Assert.False(LinkRegisterScan.RestoresLinkFrom(Word, DataFetch, 3));             // leaves by b first
    }
}
