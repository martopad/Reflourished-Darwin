/* Linux: environ is a real global; Darwin's _NSGetEnviron hands out the address of the live
 * pointer, which is what the guest walks when it reads its environment. */
#pragma once
extern char **environ;
#define _NSGetEnviron() (&environ)