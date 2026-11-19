# wclap_thread_attach(start_arg): the first half of wasi-libc's wasi_thread_start (wasi_thread_start.s), on the
# instance that calls it. wasi-libc's start_args begin { void *stack; void *tls_base; ... } (pthread_create.c): the
# only layout this shim (ABI 1) depends on.
	.text
	.export_name	wclap_thread_attach, wclap_thread_attach
	.globaltype	__stack_pointer, i32
	.globaltype	__tls_base, i32
	.globl	wclap_thread_attach
	.type	wclap_thread_attach,@function
wclap_thread_attach:
	.functype	wclap_thread_attach (i32) -> ()
	local.get	0
	i32.load	0
	global.set	__stack_pointer
	local.get	0
	i32.load	4
	global.set	__tls_base
	end_function
