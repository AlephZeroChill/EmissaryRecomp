// Printer: golden output (the format is documented in print.h and must stay stable).
#include "harness.h"

#include "ir/builder.h"
#include "ir/passes.h"
#include "ir/print.h"

#include <string>

using namespace poyopc;
using namespace poyopc::ir;

TEST(ir_print_golden) {
    Builder b(0x80001000u);
    b.NoteCode(0x80001000u);
    b.NoteCode(0x80001004u);
    const BlockId loop = b.NewBlock(0x80001004u), out = b.NewBlock(0x80001010u);
    b.Jump(loop);
    b.SetInsertBlock(loop);
    const ValueId x = b.Add(b.Get(GprReg(3)), b.ConstI32(0x10));
    b.Set(GprReg(3), x);
    b.Store32(x, b.ShlI(x, 2));
    const ValueId c = b.CmpS(x, b.Get(GprReg(4)));
    b.Set(CrReg(0), c);
    b.Branch(b.CrBit(c, 0), loop, out);
    b.Seal(loop);
    b.Seal(out);
    b.SetInsertBlock(out);
    b.CallHelper(HelperId::MtSpr, 272, b.Get(GprReg(5)));
    b.Interp(0x8000100Cu, 0x7C0004ACu);
    b.HostExit(ExitReason::Syscall, 0x80001014u);
    Function f = b.Finish();
    FuseCompareBranches(f);
    const std::string want =
        "func entry=0x80001000\n"
        "block0 pc=0x80001000 barrier-entry preds=[]\n"
        "  v10:i32 = LoadReg r3\n"
        "  v11:i32 = LoadReg r4\n"
        "  v13:i32 = LoadReg r5\n"
        "  Jump block1\n"
        "block1 pc=0x80001004 preds=[block0, block1]\n"
        "  v1:i32 = Phi [block0: v10, block1: v3]\n"
        "  v2:i32 = ConstI32 0x10\n"
        "  v3:i32 = Add v1, v2\n"
        "  v4:i32 = ShlI v3, 2\n"
        "  Store32 v3, v4\n"
        "  v7:i64 = CmpS v3, v11\n"
        "  v8:i32 = CrBit v7, 0 !fused\n"
        "  Branch v8, block1, block2 !fused\n"
        "block2 pc=0x80001010 preds=[block1]\n"
        "  CallHelper MtSpr #0x110, v13\n"
        "  StoreReg r3, v3\n"
        "  StoreReg cr0, v7\n"
        "  Interp pc=0x8000100c word=0x7c0004ac\n"
        "  HostExit syscall 0x80001014\n"
        "code [0x80001000, 0x80001008)\n";
    const std::string got = Print(f);
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "got:\n%s", got.c_str());
}
