#include <stdio.h>
#include <stdlib.h>
#include <dlfcn.h>
#include <string.h>
#include <unistd.h>
#include <stdbool.h>
#include <string.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <stdarg.h>
#include <fcntl.h>
#include <libgen.h>
#define BUMP_ALLOC 4096
#define HASH_SIZE 51200 
#define M 0
#define F 1
#define R 2
#define C 3

/* initialising the memory log structure, all logs are made out of it */
typedef struct{
  bool tomb;
  size_t user_size;
  void *ptr;
  unsigned mode;
  void *old_ptr;
}mem_log;


/* Bump allocator free guardrail (made so that free never tries to free whatever dlsym allocates because otherwise it will crash the program.) 
 * ##REMEMBER: dlsym allocates in the .data segment and you cant free stuff that is in .data##*/
typedef struct{
  bool init;
  void *bump_allocator_address;
}dlsym_free_guard;

/* All static variabes declaratioins made to let dlsym first allocate data in the bump allocator instead of triggering an infinite*
 * recursion using malloc. For each first time getting called for any of these functions, it never goes back to it again.       */
static bool malloc_initialize;
static bool free_initialize;
static bool realloc_initialize;
static bool calloc_initialize;
static bool unistd_exit_initialize;
static bool stdlib_exit_initialize;
static bool syscall_exit_initialize;
static bool mem_leak_disable;

//Static Variables for environment variables (logs and free)
static bool free_mem;
static bool log_mem;

//file descriptor of the log file
static int fd;

/* Hash table initialisation in .data segment to keep tracks of allocations */
static mem_log hash_t[HASH_SIZE];

/*True when the hash table is full*/
static bool hashtable_full = false;

/*initialization of bumb allocators*/
static uint8_t bump_malloc[BUMP_ALLOC];
static uint8_t bump_calloc[BUMP_ALLOC];

/*initialization of guardrail variables to avoid freeing what dlsym allocates*/
static dlsym_free_guard avoid_freeing_dlsym_malloc;
static dlsym_free_guard avoid_freeing_dlsym_calloc;

/* dlsym real function pointers declaractions */
static void *(*real_malloc)(size_t)=NULL;
static void (*real_free)(void *)=NULL;
static void *(*real_realloc)(void*,size_t)=NULL;
static void *(*real_calloc)(size_t,size_t)=NULL;
static void (*real_uniExit)(int)=NULL;
static void (*real_stdExit)(int)=NULL;
static long (*real_syscall)(long,...)=NULL;

/*All intercepted functions declarations*/
void *malloc(size_t);
void *calloc(size_t,size_t);
void *realloc(void *, size_t);
void free(void *);
void _exit(int);
void _Exit(int);
long syscall(long, ...);



/* first operations the program executes */
static void __attribute__((constructor)) initialize(int argc, char *argv[]){
  char *env_free = getenv("MM_FREE");
  char *env_log = getenv("MM_LOG");
 
  if(env_free){
    if(strcmp(env_free, "1") == 0){
      free_mem = true;
    }else{
      free_mem = false;
    }
  }else{
    free_mem = false;
  }

  pid_t pid = getpid();
  char program_name[strlen(basename(argv[0])) + 1];
  strcpy(program_name, basename(argv[0]));

  int size = strlen(basename(argv[0])) + 6;
  char tmpChar[2];
  size += snprintf(tmpChar, 2, "%d",pid);

  char file_name[size];
  snprintf(file_name, size, "%s_%d.log", program_name, pid);

  /*
    *S_IWUSR | S_IRUSR: has read, write permission. 
    *O_CREAT: if the path is nonexistant than create the file.
    *O_RDWR: file access mode for read/write.
  */
  fd = open(file_name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, S_IWUSR | S_IRUSR);
  if(fd == -1){
    char *error = "\033[33m(*) Failed to create log file, all logging will be done on stderr\033[0m\n";
    write(2,error, strlen(error));
    fd = 2;
  }

  if(env_log){
    if(strcmp(env_log, "1") == 0){
      log_mem = true;
    }else{
      log_mem = false;
    }
  }else{
    log_mem = false;
  }
}

/* Insertion of allocations to the hash table */
static int hash_insert(mem_log *log){
  if(hashtable_full){
    return -1;
  }

  int slot=((uintptr_t)(log->ptr)) % HASH_SIZE;
  int init = slot;
  do{
    if(hash_t[slot].ptr==NULL){
      hash_t[slot]=(*log);
      return 0;
    }
    if(slot+1==HASH_SIZE){
      slot=0;
      if(slot == init){
        hashtable_full = true;
        write(fd, "(*) HASH TABLE IS FULL\n", 23);
        return -1;
      }
    }
    else{
      slot++;
      if(slot == init){
        hashtable_full = true;
        write(fd, "(*) HASH TABLE IS FULL\n", 23);
        return -1;
      }
    }
  }while(slot<HASH_SIZE);
  return -1;
}

/* Deletion of allocations in the hash table and in memory */
static int hash_del(mem_log *log){
  unsigned slot;
  unsigned search;
  search=0;
  if(log->ptr != NULL){
    if(log->old_ptr == NULL){
      slot=((uintptr_t)(log->ptr)) % HASH_SIZE;
      do{
        if(hash_t[slot].ptr == log->ptr){
          hash_t[slot].tomb = true;
          hash_t[slot].ptr = NULL;
          hashtable_full = false;
          return 0;
        }
        else if(slot+1 == HASH_SIZE){
          slot = 0;
          search++;
        }
        else{
          slot++;
          search++;
        }

        if((!hash_t[slot].tomb && hash_t[slot].ptr == NULL) || search == HASH_SIZE){
          return -1;
        }
        
      }while(slot<HASH_SIZE);
      return -1;
    }else{
      slot=((uintptr_t)(log->old_ptr)) % HASH_SIZE;
      do{
        if(hash_t[slot].ptr == log->old_ptr){
          hash_t[slot].tomb = true;
          hash_t[slot].ptr = NULL;
          hashtable_full = false;
          return 0;
        }
        else if(slot+1 == HASH_SIZE){
          slot=0;
          search++;
        }
        else{
          slot++;
          search++;
        }

        if((!hash_t[slot].tomb && hash_t[slot].ptr == NULL) || search == HASH_SIZE){
          return -1;
        }

      }while(slot<HASH_SIZE);
      return -1;
    }
  }
  return -1;
}

/* Function that handles all text log prompts */
static void custom_write(mem_log *log)
{
  static char bytes_allocated[14];
  static char memaddr_name[17];
  static char memaddr_oldname[17];
  if(log->mode==M){
    size_t bytes_char=snprintf(bytes_allocated,14,"%zu",log->user_size);
    int memaddr_size=snprintf(memaddr_name,17,"%p",log->ptr);
    write(fd,"[MALLOC ]\t",10);
    write(fd,memaddr_name,memaddr_size);
    write(fd,"\t",1);
    write(fd,bytes_allocated,bytes_char);
    write(fd," Bytes\n",7);
  }
  else if(log->mode==F){
    int memaddr_size=snprintf(memaddr_name,17,"%p",log->ptr);
    write(fd,"[FREE   ]\t",10);
    write(fd,memaddr_name,memaddr_size);
    write(fd,"\n",1);
  }else if(log->mode==R){
    int memaddr_size=snprintf(memaddr_name,17,"%p",log->ptr);
    int memaddr_oldname_size=snprintf(memaddr_oldname,17,"%p",log->old_ptr);
    size_t bytes_size=snprintf(bytes_allocated,14,"%zu",log->user_size);
    write(fd,"[REALLOC]\t",10);
    write(fd,memaddr_oldname,memaddr_oldname_size);
    write(fd," -> ",4);
    write(fd,memaddr_name,memaddr_size);
    write(fd,"\t(",2);
    write(fd,bytes_allocated,bytes_size);
    write(fd," Bytes)\n",8);
  }else if(log->mode==C){
    int memaddr_size=snprintf(memaddr_name,17,"%p",log->ptr);
    size_t bytes_size=snprintf(bytes_allocated,14,"%zu",log->user_size);
    write(fd,"[CALLOC ]\t",10);
    write(fd,memaddr_name,memaddr_size);
    write(fd,"\t",1);
    write(fd,bytes_allocated,bytes_size);
    write(fd," Bytes\n",7);
  }
}

/* Malloc function wrapper */
void *malloc(size_t bytes)
{
  mem_log malloc_log={false,0,NULL,M,NULL};
  if(malloc_initialize || free_initialize || realloc_initialize || calloc_initialize || unistd_exit_initialize || stdlib_exit_initialize || syscall_exit_initialize){
    static int offset;
    void *send=&bump_malloc[offset];
    
    avoid_freeing_dlsym_malloc.init = 1;
    avoid_freeing_dlsym_malloc.bump_allocator_address = send;

    offset+=bytes;
    return send;
  }
  if(!real_malloc){
      malloc_initialize=1;
      real_malloc= (void *(*)(size_t))dlsym(RTLD_NEXT,"malloc");
      malloc_initialize=0;
  }
  void *ret_ptr=real_malloc(bytes);

  /*No logging if malloc fails*/
  if(ret_ptr == NULL){
    char *failed_allocation = "(*) FAILED MALLOC ALLOCATION\n";
    write(fd, failed_allocation, strlen(failed_allocation));
    return ret_ptr;
  }
  
  malloc_log.user_size=bytes;
  malloc_log.ptr=ret_ptr;
  hash_insert(&malloc_log);

  if(log_mem){
    custom_write(&malloc_log);
  }

  return ret_ptr;
}

/* Free function wrapper */
void free(void *ptr){
  /*Checking whether the address is from the bump allocator*/
  if(avoid_freeing_dlsym_malloc.init == 1){
    if(avoid_freeing_dlsym_malloc.bump_allocator_address == ptr){
      return;
    }
  }

  if(avoid_freeing_dlsym_calloc.init == 1){
    if(avoid_freeing_dlsym_calloc.bump_allocator_address == ptr){
      return;
    }
  }
  /***********************************************************/

  mem_log free_log={true,0,NULL,F,NULL};
  free_log.ptr=ptr;
  if(!real_free){
    free_initialize=1;
    real_free=(void (*)(void *))dlsym(RTLD_NEXT,"free");
    free_initialize=0;
  }
  hash_del(&free_log);

  if(log_mem){
    custom_write(&free_log);
  }

  return real_free(ptr);
}


/* Realloc function wrapper */
void *realloc(void *ptr,size_t bytes){
  if(!real_realloc){
    realloc_initialize=1;
    real_realloc=(void *(*)(void *,size_t))dlsym(RTLD_NEXT,"realloc");
    realloc_initialize=0;
  }
  void *ret_ptr=real_realloc(ptr,bytes);

  /*No logging if malloc fails*/
  if(ret_ptr == NULL && bytes != 0){
    char *failed_allocation = "(*) FAILED REALLOC ALLOCATION\n";
    write(fd, failed_allocation, strlen(failed_allocation));
    return ret_ptr;
  }

  mem_log realloc_log={false,0,NULL,R,NULL};
  if(ptr == NULL){
    realloc_log.user_size=bytes;
    realloc_log.ptr=ret_ptr;
    realloc_log.mode=M;
    hash_insert(&realloc_log);

    if(log_mem){
      custom_write(&realloc_log);
    }

    return ret_ptr;
  }
  else if(bytes==0){
    realloc_log.user_size=bytes;
    realloc_log.ptr=ptr;
    realloc_log.mode=F;
    hash_del(&realloc_log);

    if(log_mem){
      custom_write(&realloc_log);
    }

    return ret_ptr;
  }
  else{
    realloc_log.user_size=bytes;
    realloc_log.ptr=ret_ptr;
    realloc_log.mode=R;
    realloc_log.old_ptr=ptr;
    hash_del(&realloc_log);
    hash_insert(&realloc_log);

    if(log_mem){
      custom_write(&realloc_log);
    }

    return ret_ptr;
  }
}

/* Calloc function wrapper */
void *calloc(size_t blocks,size_t bytes){
  mem_log calloc_log={false,0,NULL,C,NULL};
  if(calloc_initialize || realloc_initialize || free_initialize || malloc_initialize || unistd_exit_initialize || stdlib_exit_initialize || syscall_exit_initialize){
    static int offset;
    void *send=&bump_calloc[offset];

    avoid_freeing_dlsym_calloc.init = 1;
    avoid_freeing_dlsym_calloc.bump_allocator_address = send;

    offset+=(int)(bytes * blocks);
    return send;
  }
  if(!real_calloc){
    calloc_initialize=1;
    real_calloc=(void *(*)(size_t,size_t))dlsym(RTLD_NEXT,"calloc");
    calloc_initialize=0;
  }
  void *ret_ptr=real_calloc(blocks,bytes);

  /*No logging if malloc fails*/
  if(ret_ptr == NULL){
    char *failed_allocation = "(*) FAILED CALLOC ALLOCATION\n";
    write(fd, failed_allocation, strlen(failed_allocation));
    return ret_ptr;
  }

  calloc_log.user_size=blocks*bytes;
  calloc_log.ptr=ret_ptr;
  hash_insert(&calloc_log);

  if(log_mem){
    custom_write(&calloc_log);
  }

  return ret_ptr;
}

/* Function that handles memory leaks prompts */
static void call_mem_leak(void){
  if(!mem_leak_disable){
    if(log_mem){
      char *title="\n\n-------MEMORY LEAKS-------\n";
      write(fd,title,strlen(title));
    }else{
      char *title="-------MEMORY LEAKS-------\n";
      write(fd,title,strlen(title));
    }
    int size_a;
    int size_s;
    char buffer_addr[17];
    char buffer_size[14];
    char total_leaked_bytes[14];
    size_t total_leaked_bytes_add=0;
    char *leak="[LEAK   ]\t\t";
    int leaks=0;
    for(int i=0;i<HASH_SIZE;i++){
      if(hash_t[i].ptr!=NULL){
        size_a=snprintf(buffer_addr,17,"%p",hash_t[i].ptr);
        size_s=snprintf(buffer_size,14,"%zu",hash_t[i].user_size);
        total_leaked_bytes_add+=hash_t[i].user_size;
        write(fd,leak,strlen(leak));
        write(fd,buffer_addr,size_a);
        write(fd,"\t(",2);
        write(fd,buffer_size,size_s);
        write(fd," Bytes)\n",8);
        leaks++;
      }
    }

    if(leaks==0){
      write(fd,"\nTotal leaked bytes: 0B\n",24);
    }else{
      write(fd,"Total leaked bytes: ",20);
      int bytes_leaked_total=snprintf(total_leaked_bytes,14,"%zu",total_leaked_bytes_add);
      write(fd,total_leaked_bytes,bytes_leaked_total);
      write(fd,"B\n",2);
    }


    bool runOnceStack = false;
    if(free_mem){
      for(int i=0;i<HASH_SIZE;i++){
         //variable to run header prompt "--ALL LEAKS FREED--" only once
         static bool runOnce = false;
         if(hash_t[i].ptr!=NULL){
            if(!runOnce){
                write(fd,"\n--ALL LEAKS FREED--\n",21);
                runOnce = true;
                runOnceStack = true;
            }
            free(hash_t[i].ptr);
         }
      }
       if(runOnceStack){
            write(fd,"Total freed bytes: ",19);
            size_t bytes_leaked_total=snprintf(total_leaked_bytes,14,"%zu",total_leaked_bytes_add);
            write(fd,total_leaked_bytes,bytes_leaked_total);
            write(fd,"B\n",2);
        }
    }
  }
}

/*************************************************************************************/
/* Wrapper around all system calls for force program exits to show memory leaks logs */
void _exit(int status){
  if(!real_uniExit){
    unistd_exit_initialize=1;
    real_uniExit=(void(*)(int))dlsym(RTLD_NEXT,"_exit");
    unistd_exit_initialize=0;
  }
  call_mem_leak();
  real_uniExit(status);
  //telling the compiler after the real exit function it will never return to this point
  __builtin_unreachable();
}

void _Exit(int status){
  if(!real_stdExit){
    stdlib_exit_initialize=1;
    real_stdExit=(void(*)(int))dlsym(RTLD_NEXT,"_Exit");
    stdlib_exit_initialize=0;
  }
  call_mem_leak();
  real_stdExit(status);
  //telling the compiler after the real exit function it will never return to this point
  __builtin_unreachable();
}

long syscall(long number,...){
  va_list args;
  va_start(args,number);
  long arg1=va_arg(args,long);
  long arg2=va_arg(args,long);
  long arg3=va_arg(args,long);
  long arg4=va_arg(args,long);
  long arg5=va_arg(args,long);
  long arg6=va_arg(args,long);
  if(!real_syscall){
    syscall_exit_initialize=1;
    real_syscall=(long(*)(long,...))dlsym(RTLD_NEXT,"syscall");
    syscall_exit_initialize=0;
  }
  if(number==SYS_exit_group || number==SYS_exit){
    call_mem_leak();
    return real_syscall(number,arg1,arg2,arg3,arg4,arg5,arg6);
  }else{
    return real_syscall(number,arg1,arg2,arg3,arg4,arg5,arg6);
  }

}
/************************************************************/

/* Always calls memory leaks logs prompts at the end of a program */
static void __attribute__((destructor)) mem_leak(){
  call_mem_leak();
}
