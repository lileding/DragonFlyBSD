#include <sys/cdefs.h>
#include <errno.h>

long __cerror(int) __dso_hidden;

long
__cerror(int error)
{
	errno = error;
	return -1;
}
