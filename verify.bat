@echo off
setlocal enabledelayedexpansion
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

echo === [1/6] Build and run rax-test (units + regression) ===
cl /nologo /O2 /W3 /Icompat rax.c rax-test.c rc4rand.c crc16.c /Fe:rax-test.exe || exit /b 1
rax-test.exe --units --regression || exit /b 1

echo === [2/6] Build and run differential fuzz oracle ===
cl /nologo /O2 /W3 /Icompat rax.c diff_fuzz.c /Fe:diff_fuzz.exe || exit /b 1
diff_fuzz.exe || exit /b 1

echo === [3/6] Build and run deterministic OOM verification ===
cl /nologo /O2 /W3 /Icompat /DRAX_MALLOC_INCLUDE=\"rax_oomv_malloc.h\" rax.c oom_verify.c /Fe:oom_verify.exe || exit /b 1
oom_verify.exe || exit /b 1

echo === [4/6] Build and run bench_mem (9 workloads + verification) ===
cl /nologo /O2 /W3 /Icompat /DRAX_MALLOC_INCLUDE=\"rax_bench_malloc.h\" rax.c bench_mem.c /Fe:bench_mem.exe || exit /b 1
bench_mem.exe || exit /b 1

echo === [5/6] Build and run ASan (units + regression + diff_fuzz + bench_mem --quick) ===
cl /nologo /O2 /Z7 /W3 /fsanitize=address /Icompat rax.c rax-test.c rc4rand.c crc16.c /Fe:rax-test-asan.exe || exit /b 1
rax-test-asan.exe --units --regression || exit /b 1
cl /nologo /O2 /Z7 /W3 /fsanitize=address /Icompat rax.c diff_fuzz.c /Fe:diff_fuzz_asan.exe || exit /b 1
diff_fuzz_asan.exe || exit /b 1
cl /nologo /O2 /Z7 /W3 /fsanitize=address /Icompat /DRAX_MALLOC_INCLUDE=\"rax_bench_malloc.h\" rax.c bench_mem.c /Fe:bench_mem_asan.exe || exit /b 1
bench_mem_asan.exe --quick || exit /b 1

echo === [6/6] ALL VERIFICATION GATES PASSED ===
exit /b 0
