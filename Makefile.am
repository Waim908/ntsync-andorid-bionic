## ntsync-android-bionic - Linux ntsync 内核驱动的用户态替代实现
##
## 只构建共享库。不提供静态库：它由 Wine 的 ntdll 运行时 dlopen 加载，
## 静态链进 ntdll 会让 src/exports.map 的版本脚本失去意义。
##
## 编译选项里有两条不能省：
##   -fvisibility=hidden   只导出头文件里那 20 个符号，内部实现不进动态符号表
##   -Wall -Wextra -Werror 这个库的并发正确性靠编译期兜底，警告不能放过

ACLOCAL_AMFLAGS = -I m4

AM_CPPFLAGS = -I$(top_srcdir)/include -I$(top_srcdir)/src
AM_CFLAGS = -std=c11 -O2 -Wall -Wextra -Werror \
            -fPIC -fvisibility=hidden \
            -D_FORTIFY_SOURCE=2 -fstack-protector-strong

lib_LTLIBRARIES = libntsync_android.la

libntsync_android_la_SOURCES = \
	src/region.c \
	src/lock.c \
	src/object.c \
	src/wait.c \
	src/sweep.c \
	src/diag.c \
	src/fdtable.c \
	src/api.c \
	src/ntsync_internal.h \
	include/ntsync_user.h

## -module + -avoid-version：libtool 默认会给共享库加版本号后缀（.so.0.0.0），
## 而 ntdll 里 dlopen 的是字面量 "libntsync_android.so"。这两个选项让它产出
## 裸 .so，不再建 .so.0 -> .so 的软链。
libntsync_android_la_LDFLAGS = \
	-module -avoid-version -no-undefined \
	-Wl,--version-script=$(top_srcdir)/src/exports.map \
	-Wl,-z,relro -Wl,-z,now \
	-Wl,--build-id=sha1

libntsync_android_la_LIBADD = $(PTHREAD_LIBS) $(DL_LIBS) $(RT_LIBS)

## 头文件随库一起装，调用方要 include 它来声明 ntsync_* 函数
include_HEADERS = include/ntsync_user.h

## 测试程序是给设备编的：要验证的正是 bionic，编成宿主程序验证的是另一个 libc。
## 所以不进 check_PROGRAMS（那会在构建机上被 make check 跑起来），只作为
## 可选目标存在，用 make tests 显式构建后自己推到设备上跑。
EXTRA_PROGRAMS = test_ntsync test_stress

## 测试程序直接编库源码，不链接 libntsync_android.so：
## 链接共享库的话产物会带一条 RUNPATH 指向构建机的 --prefix/lib，推到设备上
## 必然找不到 .so；靠 LD_LIBRARY_PATH 兜的话，两个文件少一个就跑不起来。
## 直接编源码之后测试程序是自足的，push 一个文件就能跑，也不受部署位置影响。
_test_srcs = $(libntsync_android_la_SOURCES)

test_ntsync_SOURCES = tests/test_ntsync.c $(_test_srcs)
test_ntsync_LDADD = $(PTHREAD_LIBS) $(DL_LIBS) $(RT_LIBS)
test_ntsync_CPPFLAGS = $(AM_CPPFLAGS)

test_stress_SOURCES = tests/test_stress.c $(_test_srcs)
test_stress_LDADD = $(PTHREAD_LIBS) $(DL_LIBS) $(RT_LIBS)
test_stress_CPPFLAGS = $(AM_CPPFLAGS)

tests: $(EXTRA_PROGRAMS)

## 设备测试程序不能被 install 带走，清掉默认规则
install-exec-local:
	@:

CLEANFILES = $(EXTRA_PROGRAMS)
