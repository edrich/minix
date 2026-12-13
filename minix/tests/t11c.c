/* t11c: a program with more ELF program headers than fit in 512 bytes on
 * amd64 (the unused thread-local variable adds a PT_TLS, nine in all).
 * libexec used to reject it with ENOEXEC.  test11e runs it: exit status 7.
 */
__thread int t11c_tls = 1;

int
main(void)
{
	return 7;
}
