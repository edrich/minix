/* Module with thread-local storage, loaded by test115 with dlopen(): its
 * TLS block is allocated dynamically (__tls_get_addr).
 */

__thread long tlsmod_init = 115;	/* .tdata */
__thread long tlsmod_zero;		/* .tbss */

long *
tlsmod_addr(void)
{
	return &tlsmod_init;
}

long
tlsmod_bump(long by)
{
	tlsmod_zero += by;
	return tlsmod_init + tlsmod_zero;
}
