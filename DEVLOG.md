This devlog got created the 16'th of december 2026.

**December 13-15:**
-   Infinite loop when the hash table was full. I fixed that by making the insert function stop when one full lap is made. Then a boolean variable gets set to true and only goes back to false if a block got deallocated. With only the full lap fix, 60,000 blocks took 1.25 s (vs 0.007 s without the monitor). Adding the `hashtable_full` flag brought it to 0.8 s.

-   Added tombstones to fix the hash_delete function. Before, when a block got deleted its slot just became empty, which broke the linear probing path of the blocks inserted after it, so free couldn't find them anymore (18,401 false leaks with 20,000 blocks, and MM_FREE=1 aborted with a double free). Now when a block gets deleted its slot gets toggled as a tombstone, and the delete function only stops searching when it finds a never used slot (not a tombstone and empty) or after HASH_SIZE steps. The insert function can still reuse any empty slot, tombstones included.

-   Logging: MM_LOG environment variable makes the per call log optional. 

-   All logs and cleanup report output goes to `<name>_<pid>.log`, this makes the monitor still report for programs like "ls" that close stderr before the report. If the monitor fails to create/open the log file, an error message is printed to stderr and everything is output to stderr which can cause no report being printed for programs that close the stderr like `ls`, `cat` etc.. 


**December 16:**
-   Failed allocations: failed `malloc`, `calloc`, and `realloc` used to insert NULL into the hashtable and log fake allocations. Now they print `(*) FAILED ... ALLOCATION` here <...> standing for whatever function was used to allocate. And it inserts nothing in the table now.

-   When the table is full the monitor prints an error message letting the user know.

-   The report letting the user know how many bytes has been leaked etc.. is now printed to the log file too.

-   realloc(p,0): glibc frees p and returns NULL by default, which is a success, but the failure check caught it first so the pointer p became a false leak, now this is fixed by checking `bytes == 0` before the check.

-   I made back then a nonsensical mistake where `realloc_log` and `calloc_log` was declared as static variables in the wrapper functions, because of this `old_ptr` kept its value from the last realloc, so when realloc(p,0) was called it searched for the wrong pointer and p became a false leak, and with MM_FREE set to 1 it triggered a double free. This issue is now fixed. Both variables are now normal locals.

-   Removed the loop in the constructor initializing the hash table, since the hash table is in the .bss segment, all values are zeroed by default therefore there is no need to manually initialize it.

-   bash segfaulted when run under the monitor. bash has its own hash_insert so there was a symbol clash (my malloc was calling bash's hash_insert instead of mine), thus to eliminate symbol clash every non intercepted functions are now static and all global variables are also marked as static.

-   Bump allocator:
        The malloc and calloc buffers are changed to  `uint8_t`.
        Added a guard so that free() skips bump blocks.  I am still working on this, I assumed that in older glibc versions dlsym allocates only once per program, but I was wrong, I tested it on glibc 2.31 and dlsym allocates once per thread that calls it, and old glibc frees that block when the thread exits. My free guard assumes that dlsym allocates only once so it only checks for the last bump allocated block, with two threads an older bump block got past the guard and aborted the program (5/5 runs). I am currently working on fixing that.
        Also on glibc 2.31 the Makefile needs `-ldl`, otherwise mm.so fails to load (undefined symbol: dlsym).


**December 17:**
-    **Fixed** I added a proper guard that checks for bump allocation by checking whether the passed address to free is in the range from beginning to end of the address of the buffer, if it is free will not act and will only return. Also added the `-ldl` flag to the Makefile. Note that `-ldl` flag must come *after* the source file in the gcc command otherwise the linker will silently drop it.

-    **The monitor is now compatible with older glibc versions.**

-    Fixed buffer size being too small in the function `custom_write`, size_t has the capacity of being at most 20 digits long but because i use snprintf i added 1 byte for the null character, before the size was 14. snprintf always ends the text with \0 inside the size you give it, so if the buffer is exactly as long as the text, the last character gets cut off. Same for the memory address, the maximum size counting the 0x for hex is 18 on 64-bit systems adding up to 19 with the null character.
        
**December 20-23**

-       Global mutex protects hash table operations.

-       `MM_FREE` is removed because it cause errors and there is no point freeing memory at the end of a program. The Linux kernel reclaims all the killed process memory anyways.

-       the "`dlsym` is running" flag was visible to every thread, so the wrong thread got bump memory. Fixed by adding the lookup thread's tid and comparing it to check whether to let it take bump allocator space.

-       `syscall(SYS_exit, 0)`: made a check that verifies if the last thread is calling it since SYS_exit kills only one thread (the calling thread). The check is done by reading into the file /proc/self/status and checking for 'Threads:', it then verifies if the number of threads exceeds 1. If the number of threads is at 2, it also verifies if the main thread is a zombie thread by checking the 'State:' line in /proc/self/status. If it is the last thread thats calling, `call_mem_leak()` is executed (the report function).

-       `ls` and `sort` hung at exit, because the report function kept the global mutex locked then another's library destructor called `free` on the same thread. Fixed by unlocking the mutex at the end of the report.

-       `realloc` race: `hash_del` deleted the old address after realloc was called, if between that time another thread calls `malloc` and allocates at that address, the `hash_del` function could end up deleting the wrong address, (The allocated one). Fixed by changing the order, first deleting the old address, saving its size using the newly made function `hash_search` in case reallocation fails then `old_ptr` is still allocated therefore re-inserted in the hash table.