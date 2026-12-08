dnl ntsync-android-bionic - Linux ntsync 内核驱动的用户态替代实现
dnl
dnl 只产出一个共享库 libntsync_android.so，不提供静态库变体：它由 Wine 的
dnl ntdll 运行时 dlopen 加载，静态链接进 ntdll 反而会让符号表和版本脚本
dnl 失去意义。
AC_PREREQ([2.69])
AC_INIT([ntsync-android-bionic], [0.2.0], [waimxj449@foxmail.com])
AC_CONFIG_SRCDIR([src/api.c])
AC_CONFIG_HEADERS([config.h])
AC_CONFIG_AUX_DIR([build-aux])
AM_INIT_AUTOMAKE([foreign subdir-objects -Wall -Werror])

AC_CONFIG_MACRO_DIRS([m4])

AC_PROG_CC
AC_PROG_INSTALL
AM_PROG_AR
LT_INIT([disable-static])

dnl 必须显式要 C11：代码用了 <stdatomic.h> 的原子操作和 _Thread_local。
dnl AC_PROG_CC 在较老的 autoconf 上会挑出 -std=gnu89，那样 _Thread_local
dnl 直接编译失败，而且报错位置在源文件里，看不出是标准选错了。
AC_LANG_PUSH([C])
AC_MSG_CHECKING([whether $CC accepts -std=c11])
saved_CFLAGS="$CFLAGS"
CFLAGS="$CFLAGS -std=c11"
AC_COMPILE_IFELSE(
  [AC_LANG_PROGRAM([[_Thread_local int tls_var;]], [[tls_var = 1; return tls_var;]])],
  [AC_MSG_RESULT([yes])],
  [AC_MSG_RESULT([no])
   AC_MSG_ERROR([C11 is required (stdatomic.h / _Thread_local)])])
CFLAGS="$saved_CFLAGS"
AC_LANG_POP([C])

dnl 头文件探测：缺一个就没法编，所以是硬要求
AC_CHECK_HEADERS([errno.h fcntl.h pthread.h stdint.h stdlib.h string.h \
                  sys/ioctl.h sys/mman.h sys/stat.h sys/types.h time.h unistd.h],
                 [],
                 [AC_MSG_ERROR([required header $ac_header not found])])

AC_CHECK_HEADERS([linux/futex.h], [],
                 [AC_MSG_ERROR([<linux/futex.h> is required; the wait engine needs futexes])])
AC_CHECK_HEADERS([sys/syscall.h], [],
                 [AC_MSG_ERROR([<sys/syscall.h> is required])])

dnl linux/ntsync.h 是可选头：有就用内核那份 uapi 定义，没有就用源码里内联的
dnl 一份（Android 的 libc 头文件常常比运行的内核旧）。见 src/ntsync_internal.h。
AC_CHECK_HEADERS([linux/ntsync.h])

dnl gettid() 在 bionic 从 API 21 起就有；glibc 只在 _GNU_SOURCE 下声明。
dnl 这里探测它是否可用，缺了就让 ntsync_internal.h 回落到 syscall(SYS_gettid)。
AC_CHECK_FUNCS([gettid])

dnl 库函数
AC_CHECK_FUNCS([clock_gettime])

AC_CHECK_LIB([dl], [dlopen], [DL_LIBS="-ldl"], [DL_LIBS=""])
AC_SUBST([DL_LIBS])
AC_CHECK_LIB([pthread], [pthread_create], [PTHREAD_LIBS="-lpthread"], [PTHREAD_LIBS=""])
AC_SUBST([PTHREAD_LIBS])
AC_CHECK_LIB([rt], [clock_gettime], [RT_LIBS="-lrt"], [RT_LIBS=""])
AC_SUBST([RT_LIBS])

dnl 16 KB 页对齐：NDK r28 起默认就是 16 KB，r27 及更早默认 4 KB。调用方
dnl （bionic-rootfs 的 build.sh）按 NDK 版本决定是否往 LDFLAGS 里加
dnl -Wl,-z,max-page-size=16384；这里不重复判断，避免两处口径不一致。
dnl 但要把最终值报出来，编译日志里能直接看到用的是哪一种。
AC_MSG_CHECKING([whether 16 KB page alignment is requested])
case "$LDFLAGS" in
  *max-page-size=16384*) AC_MSG_RESULT([yes (from LDFLAGS)]) ;;
  *) AC_MSG_RESULT([no (linker default; NDK r28+ already aligns to 16 KB)]) ;;
esac

AC_CONFIG_FILES([Makefile])
AC_OUTPUT
