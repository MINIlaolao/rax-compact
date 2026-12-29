DEBUG?= -g -ggdb
CFLAGS?= -O2 -Wall -Wextra -std=c99
LDFLAGS= -lm
ASAN_FLAGS?= -O2 -g -Wall -Wextra -std=c99 -fsanitize=address,undefined -fno-omit-frame-pointer

all: rax-test rax-oom-test

rax.o: rax.h
rax-test.o: rax.h
rax-oom-test.o: rax.h

rax-test: rax-test.o rax.o rc4rand.o crc16.o
	$(CC) -o $@ $^ $(LDFLAGS) $(DEBUG)

rax-oom-test: rax-oom-test.o rax.o
	$(CC) -o $@ $^ $(LDFLAGS) $(DEBUG)

diff_fuzz: rax.c diff_fuzz.c rax.h
	$(CC) $(CFLAGS) -o $@ rax.c diff_fuzz.c $(LDFLAGS)

oom_verify: rax.c oom_verify.c rax.h rax_oomv_malloc.h
	$(CC) $(CFLAGS) -DRAX_MALLOC_INCLUDE=\"rax_oomv_malloc.h\" -o $@ rax.c oom_verify.c $(LDFLAGS)

bench_mem: rax.c bench_mem.c rax.h rax_bench_malloc.h
	$(CC) $(CFLAGS) -DRAX_MALLOC_INCLUDE=\"rax_bench_malloc.h\" -o $@ rax.c bench_mem.c $(LDFLAGS)

bench_linux_rss: rax.c bench_linux_rss.c rax.h rax_real_malloc.h
	$(CC) $(CFLAGS) -DRAX_MALLOC_INCLUDE=\"rax_real_malloc.h\" -o $@ rax.c bench_linux_rss.c $(LDFLAGS)

test: rax-test diff_fuzz oom_verify
	./rax-test --units --regression
	./diff_fuzz
	./oom_verify --strict

asan: rax.c rax-test.c diff_fuzz.c oom_verify.c rax.h
	$(CC) $(ASAN_FLAGS) -o rax-test-asan rax.c rax-test.c rc4rand.c crc16.c $(LDFLAGS)
	./rax-test-asan --units --regression
	$(CC) $(ASAN_FLAGS) -o diff_fuzz-asan rax.c diff_fuzz.c $(LDFLAGS)
	./diff_fuzz-asan
	$(CC) $(ASAN_FLAGS) -DRAX_MALLOC_INCLUDE=\"rax_oomv_malloc.h\" -o oom_verify-asan rax.c oom_verify.c $(LDFLAGS)
	./oom_verify-asan --strict

bench: bench_mem
	./bench_mem

bench-linux: bench_linux_rss
	./bench_linux_rss

.c.o:
	$(CC) -c $(CFLAGS) $(DEBUG) $<

clean:
	rm -f rax-test rax-oom-test diff_fuzz oom_verify bench_mem bench_linux_rss \
	      rax-test-asan diff_fuzz-asan oom_verify-asan *.gcda *.gcov *.gcno *.o
