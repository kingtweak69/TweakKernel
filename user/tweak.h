#pragma once

#define TWEAK_PROT_READ 1
#define TWEAK_PROT_WRITE 2
#define TWEAK_PROT_EXEC 4

#define TWEAK_ERR_NOSYS 1
#define TWEAK_ERR_FAULT 2
#define TWEAK_ERR_INVAL 3
#define TWEAK_ERR_NOMEM 4
#define TWEAK_ERR_BADH 5
#define TWEAK_ERR_PERM 6
#define TWEAK_ERR_AGAIN 7

long tweak_write(const char *buf, unsigned long len);
long tweak_yield(void);
void tweak_exit(long status);
long tweak_map(unsigned long len);
long tweak_handle(long id);
unsigned long tweak_ticks(void);
long tweak_call(unsigned long number);
long tweak_sleep(unsigned long ticks);
long tweak_spawn(const char *name, unsigned long len, long port);
long tweak_wait(long id);
long tweak_anon(unsigned long len, unsigned long prot);
long tweak_unmap(long id);
long tweak_port(void);
long tweak_send(long id, const char *buf, unsigned long len);
long tweak_recv(long id, char *buf, unsigned long len);
long tweak_abi(void);
long tweak_inherit(void);

#define TWEAK_RIGHT_SEND 4u
#define TWEAK_RIGHT_RECV 8u
long tweak_close(long id);
long tweak_protect(long id, unsigned long prot);
long tweak_dup_port(long id, unsigned long rights);
