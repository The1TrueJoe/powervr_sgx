/* SPDX-License-Identifier: MIT */
/* Copyright © 2026 Joseph Telaak */

// llvm_jitcheck: does MCJIT link and run code here the way gallivm does (the
// draw module's vertex shader JIT)? Built against mesa/cross/llvm.sh's LLVM.
//
//   llvm_jitcheck [CPU [+attr,...]]
//
// Prints the triple, CPU and features LLVM detects (what gallivm passes as
// -mcpu/-mattr; CPU and attrs override them), whether the runtime symbols JIT
// code calls are exported (dlsym) and whether LLVM's own lookup finds them,
// then JIT-compiles a function like gallivm's (no nounwind, a vector floor,
// an unsigned divide) and links it twice: with dlsym only, then with LLVM's
// lookup. Exit 0: LLVM's lookup links it and it computes the right values.
#include <dlfcn.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <llvm/ADT/StringMap.h>
#include <llvm/AsmParser/Parser.h>
#include <llvm/ExecutionEngine/ExecutionEngine.h>
#include <llvm/ExecutionEngine/MCJIT.h>
#include <llvm/ExecutionEngine/SectionMemoryManager.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/DynamicLibrary.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Host.h>

using namespace llvm;

// floor of a vector: floorf calls on a core without VRINT; udiv:
// __aeabi_uidiv without a divider; no nounwind: an .ARM.exidx entry
static const char ir[] = R"(
define i32 @f(ptr %p, i32 %a, i32 %b) {
  %v = load <4 x float>, ptr %p, align 4
  %fl = call <4 x float> @llvm.floor.v4f32(<4 x float> %v)
  store <4 x float> %fl, ptr %p, align 4
  %q = udiv i32 %a, %b
  ret i32 %q
}
declare <4 x float> @llvm.floor.v4f32(<4 x float>)
)";

// the lookup an unpatched LLVM falls back to on Linux
struct DlsymMM : SectionMemoryManager {
	uint64_t getSymbolAddress(const std::string &name) override
	{
		return (uint64_t)(uintptr_t)dlsym(RTLD_DEFAULT, name.c_str());
	}
};

static std::string cpu;
static std::vector<std::string> attrs;

static bool run(const char *what, std::unique_ptr<RTDyldMemoryManager> mm)
{
	LLVMContext ctx;
	SMDiagnostic diag;
	std::unique_ptr<Module> m = parseAssemblyString(ir, diag, ctx);
	if (!m) {
		diag.print("llvm_jitcheck", errs());
		return false;
	}
	std::string err;
	EngineBuilder b(std::move(m));
	b.setEngineKind(EngineKind::JIT)
		.setErrorStr(&err)
		.setOptLevel(CodeGenOptLevel::Default)
		.setMCJITMemoryManager(std::move(mm))
		.setMCPU(cpu)
		.setMAttrs(attrs);
	std::unique_ptr<ExecutionEngine> ee(b.create());
	if (!ee) {
		printf("%s: no engine: %s\n", what, err.c_str());
		return false;
	}
	uint64_t addr = ee->getFunctionAddress("f"); // links it, as gallivm does
	if (ee->hasError() || !addr) {
		// (gallivm would run it now, its calls unrelocated)
		printf("%s: link FAILED: %s\n", what, ee->getErrorMessage().c_str());
		return false;
	}
	float v[4] = {1.5f, -1.5f, 2.0f, -0.25f};
	const float want[4] = {1.0f, -2.0f, 2.0f, -1.0f};
	unsigned q = ((unsigned (*)(float *, unsigned, unsigned))(uintptr_t)addr)(v, 100, 7);
	bool ok = q == 14 && !memcmp(v, want, sizeof(v));
	printf("%s: linked, ran: %u %g %g %g %g (%s)\n", what, q, v[0], v[1], v[2], v[3],
	       ok ? "right" : "WRONG");
	return ok;
}

int main(int argc, char **argv)
{
	InitializeNativeTarget();
	InitializeNativeTargetAsmPrinter();

	cpu = argc > 1 ? argv[1] : sys::getHostCPUName().str();
	if (argc > 2) {
		for (const char *s = argv[2]; *s;) {
			const char *e = strchr(s, ',');
			attrs.emplace_back(s, e ? e - s : strlen(s));
			s = e ? e + 1 : s + strlen(s);
		}
	} else {
		for (auto &f : sys::getHostCPUFeatures()) // as lp_build_fill_mattrs
			attrs.push_back((f.second ? "+" : "-") + f.first().str());
	}
	printf("triple %s\ncpu %s\nmattr", sys::getProcessTriple().c_str(), cpu.c_str());
	for (size_t i = 0; i < attrs.size(); i++)
		printf("%c%s", i ? ',' : ' ', attrs[i].c_str());
	printf("\n");

	// the process as a symbol source, as creating an MCJIT engine does
	sys::DynamicLibrary::LoadLibraryPermanently(nullptr);
	static const char *const syms[] = {"floorf", "__aeabi_memcpy", "__aeabi_uidiv",
					   "__aeabi_unwind_cpp_pr0"};
	for (const char *s : syms)
		printf("%-24s dlsym %s, LLVM %s\n", s, dlsym(RTLD_DEFAULT, s) ? "yes" : "no",
		       RTDyldMemoryManager::getSymbolAddressInProcess(s) ? "yes" : "no");

	run("dlsym only", std::make_unique<DlsymMM>());
	bool ok = run("LLVM lookup", std::make_unique<SectionMemoryManager>());
	printf("%s\n", ok ? "OK" : "FAIL");
	return ok ? 0 : 1;
}
