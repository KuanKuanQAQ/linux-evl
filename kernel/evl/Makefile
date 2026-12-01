obj-$(CONFIG_EVL) += evl.o sched/ lib/ net/

evl-y :=		\
	clock.o		\
	control.o	\
	factory_core.o	\
	factory_boot.o	\
	factory_lkl.o	\
	factory_linux.o	\
	factory_rofs.o	\
	file.o		\
	inband_notify.o	\
	init.o		\
	memory.o	\
	monitor.o	\
	mutex.o		\
	namespace.o	\
	observable.o	\
	poll.o		\
	proxy.o		\
	random.o	\
	sem.o		\
	stax.o		\
	syscall.o	\
	thread.o	\
	tick.o		\
	timer.o		\
	wait.o		\
	work.o		\
	xbuf.o

evl-y += lkl_host.o lkl_pool.o lkl_jmpbuf.o lkl_blob.o

OBJECT_FILES_NON_STANDARD_lkl_jmpbuf.o := y

evl-$(CONFIG_FTRACE) +=	trace.o
