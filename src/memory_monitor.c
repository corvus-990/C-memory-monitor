#define _GNU_SOURCE

/*
 * Using Google's linux-syscall-support (BSD-3-Clause) to invoke
 * sys_gettid() directly via inline assembly, bypassing our syscall wrapper.
*/
#include "../third_party/lss/linux_syscall_support.h"
#include "../libs/stoi.h"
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
#include <pthread.h>

 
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

/* structure for the bump allocator, so that no other thread can allocate in the bump if 
 * the actual thread is in the process of allocating.   */
typedef struct{
  bool get_in;
  pid_t tid;
}bump_check;

/* All static variabes declaratioins made to let dlsym first allocate data in the bump allocator instead of triggering an infinite*
 * recursion using malloc. For each first time getting called for any of these functions, it never goes back to it again.       */
static bump_check malloc_initialize;
static bump_check free_initialize;
static bump_check realloc_initialize;
static bump_check calloc_initialize;
static bump_check unistd_exit_initialize;
static bump_check stdlib_exit_initialize;
static bump_check syscall_exit_initialize;

//Static Variable for environment variable (logs)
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

/*All custom functions prototypes*/
static void call_mem_leak(void);
static int hash_insert(mem_log *);
static int hash_del(mem_log *);
static void* hash_search(void *);

/*Global mutex || Thread safety*/
static pthread_mutex_t glock = PTHREAD_MUTEX_INITIALIZER;

/*Run the mem_leak report only once if many threads call*/
static pthread_once_t mem_leak_lock = PTHREAD_ONCE_INIT;


/* first operations the program executes */
static void __attribute__((constructor)) initialize(int argc, char *argv[]){
  char *env_log = getenv("MM_LOG");
 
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

/*
 *searches the size, this function is used for realloc to give back the actual size of the 
 *pointer if the reallocation fails.
 *If the search fails the function returns the ptr that has been sent.
 *If it succeeds it sends a pointer to the hash_t slot.
*/
static void* hash_search(void *ptr){
  pthread_mutex_lock(&glock);

  int slot = (uintptr_t)ptr % HASH_SIZE;
  int search = 0;
  do{
    if(hash_t[slot].ptr == ptr){
      pthread_mutex_unlock(&glock);
      return &hash_t[slot];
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
      pthread_mutex_unlock(&glock);
      return ptr;
    }
    
  }while(slot < HASH_SIZE);
  pthread_mutex_unlock(&glock);
  return ptr;
}

/* Insertion of allocations to the hash table */
static int hash_insert(mem_log *log){
  pthread_mutex_lock(&glock);
  if(hashtable_full){
    pthread_mutex_unlock(&glock);
    return -1;
  }

  int slot=((uintptr_t)(log->ptr)) % HASH_SIZE;
  int init = slot;
  do{
    if(hash_t[slot].ptr==NULL){
      hash_t[slot]=(*log);
      pthread_mutex_unlock(&glock);
      return 0;
    }
    if(slot+1==HASH_SIZE){
      slot=0;
      if(slot == init){
        hashtable_full = true;
        write(fd, "(*) HASH TABLE IS FULL\n", 23);
        pthread_mutex_unlock(&glock);
        return -1;
      }
    }
    else{
      slot++;
      if(slot == init){
        hashtable_full = true;
        write(fd, "(*) HASH TABLE IS FULL\n", 23);
        pthread_mutex_unlock(&glock);
        return -1;
      }
    }
  }while(slot<HASH_SIZE);

  pthread_mutex_unlock(&glock);
  return -1;
}

/* Deletion of allocations in the hash table and in memory */
static int hash_del(mem_log *log){
  unsigned slot;
  unsigned search;
  search=0;

  pthread_mutex_lock(&glock);
  if(log->ptr != NULL){
    if(log->old_ptr == NULL){
      slot=((uintptr_t)(log->ptr)) % HASH_SIZE;
      do{
        if(hash_t[slot].ptr == log->ptr){
          hash_t[slot].tomb = true;
          hash_t[slot].ptr = NULL;
          hashtable_full = false;
          pthread_mutex_unlock(&glock);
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
          pthread_mutex_unlock(&glock);
          return -1;
        }
        
      }while(slot<HASH_SIZE);
      pthread_mutex_unlock(&glock);
      return -1;
    }else{
      slot = ((uintptr_t)(log->old_ptr)) % HASH_SIZE;
      do{
        if(hash_t[slot].ptr == log->old_ptr){
          hash_t[slot].tomb = true;
          hash_t[slot].ptr = NULL;
          hashtable_full = false;
          pthread_mutex_unlock(&glock);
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
          pthread_mutex_unlock(&glock);
          return -1;
        }

      }while(slot<HASH_SIZE);
      pthread_mutex_unlock(&glock);
      return -1;
    }
  }
  pthread_mutex_unlock(&glock);
  return -1;
}

/* Function that handles all text log prompts */
static void custom_write(mem_log *log)
{
  pthread_mutex_lock(&glock);
  static int size_buffer_bytes_allocated = 21;
  static int size_buffer_memaddr = 19;

  static char bytes_allocated[21];
  static char memaddr_name[19];
  static char memaddr_oldname[19];

  if(log->mode==M){
    size_t bytes_char = snprintf(bytes_allocated, size_buffer_bytes_allocated, "%zu", log->user_size);
    int memaddr_size = snprintf(memaddr_name, size_buffer_memaddr, "%p", log->ptr);
    write(fd,"[MALLOC ]\t",10);
    write(fd,memaddr_name,memaddr_size);
    write(fd,"\t",1);
    write(fd,bytes_allocated,bytes_char);
    write(fd," Bytes\n",7);
  }
  else if(log->mode==F){
    int memaddr_size = snprintf(memaddr_name,size_buffer_memaddr,"%p",log->ptr);
    write(fd,"[FREE   ]\t",10);
    write(fd,memaddr_name,memaddr_size);
    write(fd,"\n",1);
  }
  else if(log->mode==R){
    int memaddr_size = snprintf(memaddr_name, size_buffer_memaddr,"%p", log->ptr);
    int memaddr_oldname_size = snprintf(memaddr_oldname, size_buffer_memaddr, "%p", log->old_ptr);
    size_t bytes_size = snprintf(bytes_allocated, size_buffer_bytes_allocated, "%zu", log->user_size);
    write(fd,"[REALLOC]\t",10);
    write(fd,memaddr_oldname,memaddr_oldname_size);
    write(fd," -> ",4);
    write(fd,memaddr_name,memaddr_size);
    write(fd,"\t(",2);
    write(fd,bytes_allocated,bytes_size);
    write(fd," Bytes)\n",8);
  }
  else if(log->mode==C){
    int memaddr_size = snprintf(memaddr_name, size_buffer_memaddr,"%p",log->ptr);
    size_t bytes_size = snprintf(bytes_allocated, size_buffer_bytes_allocated, "%zu", log->user_size);
    write(fd,"[CALLOC ]\t",10);
    write(fd,memaddr_name,memaddr_size);
    write(fd,"\t",1);
    write(fd,bytes_allocated,bytes_size);
    write(fd," Bytes\n",7);
  }
  pthread_mutex_unlock(&glock);
}

/* Malloc function wrapper */
void *malloc(size_t bytes)
{
  mem_log malloc_log={false,0,NULL,M,NULL};
  if((malloc_initialize.get_in && malloc_initialize.tid == sys_gettid())|| (free_initialize.get_in && free_initialize.tid == sys_gettid()) || (realloc_initialize.get_in && realloc_initialize.tid == sys_gettid()) || (calloc_initialize.get_in && calloc_initialize.tid == sys_gettid()) || (unistd_exit_initialize.get_in && unistd_exit_initialize.tid == sys_gettid()) || (stdlib_exit_initialize.get_in && stdlib_exit_initialize.tid == sys_gettid()) || (syscall_exit_initialize.get_in && syscall_exit_initialize.tid == sys_gettid())){
    static int offset;
    void *send=&bump_malloc[offset];
    offset+=bytes;
    return send;
  }
  if(!real_malloc){
      pthread_mutex_lock(&glock);

      malloc_initialize.get_in = true;
      malloc_initialize.tid = sys_gettid();
      real_malloc= (void *(*)(size_t))dlsym(RTLD_NEXT,"malloc");
      malloc_initialize.get_in = false;
      malloc_initialize.tid = -1;

      pthread_mutex_unlock(&glock);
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

/* Calloc function wrapper */
void *calloc(size_t blocks,size_t bytes){
  mem_log calloc_log={false,0,NULL,C,NULL};

  if((malloc_initialize.get_in && malloc_initialize.tid == sys_gettid())|| (free_initialize.get_in && free_initialize.tid == sys_gettid()) || (realloc_initialize.get_in && realloc_initialize.tid == sys_gettid()) || (calloc_initialize.get_in && calloc_initialize.tid == sys_gettid()) || (unistd_exit_initialize.get_in && unistd_exit_initialize.tid == sys_gettid()) || (stdlib_exit_initialize.get_in && stdlib_exit_initialize.tid == sys_gettid()) || (syscall_exit_initialize.get_in && syscall_exit_initialize.tid == sys_gettid())){
    static int offset;
    void *send=&bump_calloc[offset];
    offset+=(int)(bytes * blocks);
    return send;
  }
  if(!real_calloc){
    pthread_mutex_lock(&glock);

    calloc_initialize.get_in = true;
    calloc_initialize.tid = sys_gettid();
    real_calloc=(void *(*)(size_t,size_t))dlsym(RTLD_NEXT,"calloc");
    calloc_initialize.get_in = false;
    calloc_initialize.tid = -1;

    pthread_mutex_unlock(&glock);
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


/* Realloc function wrapper */
void *realloc(void *ptr,size_t bytes){
  if(!real_realloc){
    pthread_mutex_lock(&glock);

    realloc_initialize.get_in = true;
    realloc_initialize.tid = sys_gettid();
    real_realloc=(void *(*)(void *,size_t))dlsym(RTLD_NEXT,"realloc");
    realloc_initialize.get_in = false;
    realloc_initialize.tid = -1;

    pthread_mutex_unlock(&glock);
  }
  mem_log realloc_log={false,0,NULL,R,NULL};

  /*deleting address now to make sure nobody allocates the address before i delete it off the table*/
  bool ptr_nonexistant;
  void *ptr_or_hashslot;
  size_t ptr_block_size;
  if(bytes == 0){
    realloc_log.user_size = bytes;
    realloc_log.ptr = ptr;
    realloc_log.mode = F;
    hash_del(&realloc_log);
  }
  else if(ptr != NULL){
    int tmp;
    realloc_log.ptr = &tmp;
    realloc_log.user_size = bytes;
    realloc_log.mode = R;
    realloc_log.old_ptr = ptr;

    /*Safety net if pointer allocation fails*/
    ptr_or_hashslot = hash_search(ptr);
    if(ptr_or_hashslot == ptr){
      ptr_nonexistant = true;
    }
    else{
      ptr_nonexistant = false;
      ptr_block_size = ((mem_log*)ptr_or_hashslot)->user_size;
    }
    /**********************/

    hash_del(&realloc_log);
  }
  /***************/

  void *ret_ptr = real_realloc(ptr,bytes);

  /*No logging if malloc fails*/
  if(ret_ptr == NULL && bytes != 0){
    if(ptr != NULL && !ptr_nonexistant){
      realloc_log.ptr = realloc_log.old_ptr;
      realloc_log.user_size = ptr_block_size;
      realloc_log.old_ptr = NULL;
      hash_insert(&realloc_log);
    }
    char *failed_allocation = "(*) FAILED REALLOC ALLOCATION\n";
    write(fd, failed_allocation, strlen(failed_allocation));
    return ret_ptr;
  }
  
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
  else if(bytes == 0){
    if(log_mem){
      custom_write(&realloc_log);
    }

    return ret_ptr;
  }
  else{
    realloc_log.ptr = ret_ptr;
    hash_insert(&realloc_log);

    if(log_mem){
      custom_write(&realloc_log);
    }

    return ret_ptr;
  }
}


/* Free function wrapper */
void free(void *ptr){
  /*Checking whether the address is from the bump allocator*/
  if((ptr >= (void *)&bump_malloc && ptr< (void *)&bump_malloc[BUMP_ALLOC]) || (ptr >= (void *)&bump_calloc && ptr < (void *)&bump_calloc[BUMP_ALLOC])){
    return;
  }
  /***********************************************************/

  mem_log free_log={true,0,NULL,F,NULL};
  free_log.ptr=ptr;
  if(!real_free){
    pthread_mutex_lock(&glock);

    free_initialize.get_in = true;
    free_initialize.tid = sys_gettid();
    real_free=(void (*)(void *))dlsym(RTLD_NEXT,"free");
    free_initialize.get_in = false;
    free_initialize.tid = -1;

    pthread_mutex_unlock(&glock);
  }

  hash_del(&free_log);

  if(log_mem && ptr != NULL){
    custom_write(&free_log);
  }

  return real_free(ptr);
}


/*************************************************************************************/
/* Wrapper around all system calls for force program exits to show memory leaks logs */
void _exit(int status){
  if(!real_uniExit){
    pthread_mutex_lock(&glock);

    unistd_exit_initialize.get_in = true;
    unistd_exit_initialize.tid = sys_gettid();
    real_uniExit=(void(*)(int))dlsym(RTLD_NEXT,"_exit");
    unistd_exit_initialize.get_in = false;
    unistd_exit_initialize.tid = -1;

    pthread_mutex_unlock(&glock);
  }
  pthread_once(&mem_leak_lock, call_mem_leak);
  real_uniExit(status);
  //telling the compiler after the real exit function it will never return to this point
  __builtin_unreachable();
}

void _Exit(int status){
  if(!real_stdExit){
    pthread_mutex_lock(&glock);

    stdlib_exit_initialize.get_in = true;
    stdlib_exit_initialize.tid = sys_gettid();
    real_stdExit=(void(*)(int))dlsym(RTLD_NEXT,"_Exit");
    stdlib_exit_initialize.get_in = false;
    stdlib_exit_initialize.tid = -1;

    pthread_mutex_unlock(&glock);
  }
  pthread_once(&mem_leak_lock, call_mem_leak);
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
    pthread_mutex_lock(&glock);

    syscall_exit_initialize.get_in = true;
    syscall_exit_initialize.tid = sys_gettid();
    real_syscall=(long(*)(long,...))dlsym(RTLD_NEXT,"syscall");
    syscall_exit_initialize.get_in = false;
    syscall_exit_initialize.tid = -1;

    pthread_mutex_unlock(&glock);
  }


  if(number == SYS_exit_group){
    pthread_once(&mem_leak_lock, call_mem_leak);
    return real_syscall(number,arg1,arg2,arg3,arg4,arg5,arg6);
  }
  else if(number == SYS_exit){
    /*Check if its the current last thread of the program*/
    pthread_mutex_lock(&glock);

    char status_buffer[4096];
    int status_fd = open("/proc/self/status", O_RDONLY, S_IRUSR);
    if(status_fd == -1){
      char *thread_count_failed_error = "(*) FAILED TO OPEN /proc/self/status";
      write(fd, thread_count_failed_error, strlen(thread_count_failed_error));
      pthread_mutex_unlock(&glock);
      return real_syscall(number,arg1,arg2,arg3,arg4,arg5,arg6);
    }

    size_t size = read(status_fd, status_buffer, 4096);
    if(size == -1){
      char *read_fail = "(*) READING /proc/self/status FAILED\n";
      write(fd, read_fail, strlen(read_fail));
      close(status_fd);
      pthread_mutex_unlock(&glock);
      return real_syscall(number,arg1,arg2,arg3,arg4,arg5,arg6);
    }

    if(size == 4096){
      status_buffer[size-1] = '\0';
    }else{
      status_buffer[size] = '\0';
    }

    char *pointing_to_threads_count = strstr(status_buffer, "Threads:");
    if(pointing_to_threads_count == NULL){
      char *threads_count_search_fail = "(*) SEARCH FOR 'Thread:' NOT FOUND IN /proc/self/status\n";
      write(fd, threads_count_search_fail, strlen(threads_count_search_fail));
      close(status_fd);
      pthread_mutex_unlock(&glock);
      return real_syscall(number,arg1,arg2,arg3,arg4,arg5,arg6);
    }
    long number_of_threads_index = pointing_to_threads_count + 9 - status_buffer;

    /*This is the actual number of threads, im checking if this is truly the last thread to print the report*/
    int number_of_threads_count = stoi(&status_buffer[number_of_threads_index], '\n');

    /*Now checking whether the state of the main thread is zombie*/
    char *pointing_to_state = strstr(status_buffer, "State:");
    if(pointing_to_state == NULL){
      char *state_search_fail = "(*) SEARCH FOR 'State:' NOT FOUND IN /proc/self/status\n";
      write(fd, state_search_fail, strlen(state_search_fail));
      close(status_fd);
      pthread_mutex_unlock(&glock);
      return real_syscall(number,arg1,arg2,arg3,arg4,arg5,arg6);
    }
    pointing_to_state = pointing_to_state + 7;

    close(status_fd);

    pthread_mutex_unlock(&glock);

    if( number_of_threads_count == 1  || (*pointing_to_state == 'Z' && number_of_threads_count == 2)){
      call_mem_leak();
    }
    return real_syscall(number,arg1,arg2,arg3,arg4,arg5,arg6);
  }
  else{
    return real_syscall(number,arg1,arg2,arg3,arg4,arg5,arg6);
  }

}
/************************************************************/


/* Function that handles memory leaks prompts */
static void call_mem_leak(void){
  pthread_mutex_lock(&glock);
  if(log_mem){
    char *title="\n\n-------MEMORY LEAKS-------\n";
    write(fd,title,strlen(title));
  }else{
    char *title="-------MEMORY LEAKS-------\n";
    write(fd,title,strlen(title));
  }

  int size_buffer_bytes_allocated = 21;
  int size_buffer_memaddr = 19;

  int size_a;
  int size_s;

  char buffer_addr[19];
  char buffer_size[21];
  char total_leaked_bytes[21];

  size_t total_leaked_bytes_add = 0;
  int leaks = 0;

  char *leak = "[LEAK   ]\t\t";
  for(int i = 0; i<HASH_SIZE; i++){
    if(hash_t[i].ptr != NULL){
      size_a = snprintf(buffer_addr, size_buffer_memaddr, "%p", hash_t[i].ptr);
      size_s = snprintf(buffer_size, size_buffer_bytes_allocated, "%zu", hash_t[i].user_size);
      total_leaked_bytes_add += hash_t[i].user_size;
      write(fd, leak, strlen(leak));
      write(fd, buffer_addr, size_a);
      write(fd, "\t(", 2);
      write(fd, buffer_size, size_s);
      write(fd, " Bytes)\n", 8);
      leaks++;
    }
  }

  if(leaks==0){
    write(fd,"\nTotal leaked bytes: 0B\n",24);
  }else{
    write(fd,"Total leaked bytes: ",20);
    int bytes_leaked_total = snprintf(total_leaked_bytes, 21, "%zu",total_leaked_bytes_add);
    write(fd,total_leaked_bytes,bytes_leaked_total);
    write(fd,"B\n",2);
  }

  pthread_mutex_unlock(&glock);
}

/* Always calls memory leaks logs prompts at the end of a program */
static void __attribute__((destructor)) mem_leak(){
  pthread_once(&mem_leak_lock, call_mem_leak);
}
