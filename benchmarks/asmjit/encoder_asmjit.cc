/* Spike: the AsmJit half of encoder.c. */
#include <asmjit/x86.h>
using namespace asmjit;
using namespace asmjit::x86;

extern "C" size_t asmjit_encode(uint32_t blocks) {
  static const CpuFeatures features = CpuInfo::host().features();
  CodeHolder code;
  code.init(Environment::host(), features);
  Assembler a(&code);
  for (uint32_t k = 0; k < blocks; k++) {
    int r = int(k % 40) * 16;
    Label over = a.new_label();
    a.cmp(dword_ptr(r12, r), 3);
    a.mov(rax, qword_ptr(r12, r + 8));
    a.add(rax, qword_ptr(r12, r + 24));
    a.long_().jo(over);
    a.mov(qword_ptr(r12, r + 32), 3);
    a.mov(qword_ptr(r12, r + 40), rax);
    a.bind(over);
  }
  return code.code_size();
}
