SDK := $(firstword $(wildcard /Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk /Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk))
SYSROOT := $(if $(SDK),-isysroot $(SDK),)
CC ?= cc
CFLAGS := $(SYSROOT) -std=c11 -O2 -Wall -Wextra -Werror
ASFLAGS := $(SYSROOT) -O2
VALUE ?= ../value.o

RT_SRCS := rt.c $(sort $(wildcard rt_*.c))
RT_OBJS := ctx_arm64.o ctx_x86_64.o $(RT_SRCS:.c=.o)
LIBS := -lpthread $(if $(filter Linux,$(shell uname -s)),-lm -lutil)

.PHONY: all test bench clean

all: libinstarrt.a

$(filter rt_crypto%.o,$(RT_OBJS)): rt_crypto_internal.h ../sodium-cc.sh
$(filter rt_crypto%.o,$(RT_OBJS)): SODIUM_CC = sh ../sodium-cc.sh --compile
rt_crypto_aes_gcm.o rt_net_http_client.o rt_pg_tls.o: ../tls-cc.sh
rt_crypto_aes_gcm.o rt_net_http_client.o rt_pg_tls.o: TLS_CC = sh ../tls-cc.sh --compile
rt_pg_tls.o: rt_net_internal.h rt_netpoll.h
rt_csprng.o rt_net_ws_frame.o rt_net_ws_upgrade.o rt_sys_fs.o rt_sys_rand.o rt_sys_uuid.o: rt_csprng.h
rt_os_builtin.o: capture.inc
rt_fs_builtin.o rt_os_builtin.o rt_net_ws_frame.o rt_sql_query.o rt_value.o: ../utf8.h
$(filter rt_net%.o,$(RT_OBJS)): rt_net_buffer.h
$(filter rt_net%.o,$(RT_OBJS)) rt_sys_cli.o: rt_net_internal.h
$(filter rt_net%.o,$(RT_OBJS)) rt_sys_cli.o test_rt: rt_netpoll.h
rt_net_http_client.o rt_net_http_parse.o rt_net_http_server.o rt_net_http_multipart.o rt_net_http_pool.o rt_net_ws_upgrade.o: rt_net_http_internal.h
rt_net_http_multipart.o: ../utf8.h
rt_unicode_nfc.o: rt_unicode_nfc_data.inc
rt_net_etf_decode.o rt_net_etf_encode.o rt_net_etf_phoenix.o: rt_net_etf_internal.h
rt_net_http_parse.o rt_net_ws_upgrade.o: rt_net_ws_internal.h
rt_sql.o rt_sql_exec.o rt_sql_query.o rt_sql_values.o: rt_sql_internal.h
$(filter rt_sql%.o,$(RT_OBJS)): ../sqlite-cc.sh
$(filter rt_sql%.o,$(RT_OBJS)): SQLITE_CC = sh ../sqlite-cc.sh --compile
rt_sys.o rt_sys_watch.o: rt_sys_internal.h
rt_sys_cmd.o rt_sys_proc.o rt_sys_proc_control.o rt_sys_proc_spawn.o: rt_sys_proc_internal.h rt_sys_internal.h
rt_sys_fs.o rt_sys_fs_fd.o rt_sys_fs_list.o rt_sys_uuid.o rt_sys_watch.o: rt_sys_fs_internal.h rt_sys_internal.h
rt_sys_encoding.o rt_sys_uuid.o: rt_sys_encoding_internal.h
rt_sys_yaml.o rt_sys_yaml_scalar.o: rt_sys_yaml_internal.h

rt_sys_time.o rt_sys_compress.o rt_sys_regex.o: rt_net_buffer.h
rt_sys_compress.o: ../zlib-cc.sh
rt_sys_compress.o: ZLIB_CC = sh ../zlib-cc.sh --compile

%.o: %.c rt.h rt_internal.h ../value.h
	$(SQLITE_CC) $(SODIUM_CC) $(TLS_CC) $(ZLIB_CC) $(CC) $(CFLAGS) -c $< -o $@

%.o: %.S
	$(CC) $(ASFLAGS) -c $< -o $@

libinstarrt.a: $(RT_OBJS) Makefile
	rm -f $@.tmp
	ar rcs $@.tmp $(RT_OBJS)
	mv $@.tmp $@

../value.o: ../value.c ../value.h ../utf8.h rt.h $(wildcard ../value/*.inc ../stdlib/*.inc)
	$(MAKE) -C .. value.o

test_rt: test_rt.c rt_internal.h rt_csprng.h rt_net_internal.h libinstarrt.a $(VALUE) ../sqlite-cc.sh ../sodium-cc.sh ../tls-cc.sh ../zlib-cc.sh
	sh ../sqlite-cc.sh --link sh ../sodium-cc.sh --link sh ../tls-cc.sh --link sh ../zlib-cc.sh --link $(CC) $(CFLAGS) test_rt.c $(VALUE) libinstarrt.a $(LIBS) -o test_rt

test: test_rt
	python3 ../tests/https_fixture.py ./test_rt

bench_rt: bench_rt.c libinstarrt.a $(VALUE) ../sqlite-cc.sh
	sh ../sqlite-cc.sh --link $(CC) $(CFLAGS) bench_rt.c $(VALUE) libinstarrt.a $(LIBS) -o bench_rt

bench: bench_rt
	./bench_rt

clean:
	rm -f $(RT_OBJS) rt_crypto_*.o libinstarrt.a libinstarrt.a.tmp test_rt bench_rt ../value.o
