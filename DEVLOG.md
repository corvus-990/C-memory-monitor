This devlog got created the 16'th of december 2026.

December 13-15:
-   Infinite loop when the hash table was full. I fixed that by making the insert function stop when one full lap is made. Then a boolean variable gets set to true and only goes back to false if a block got deallocated. At first i only had the full lap added and not the hashtable_full flag which made the program aproximately 180x times slower when 60,000 blocks were allocated (hash_size set to default 52,000). Before: 1.25s After: 0.8s 

-   Added tombstones to make the hash_delete function more performant. When a block gets inserted and uses linear probing to get logged, the monitor just detects the first non tombstone (never used) index in the hashtable and exits. Of course every block inserted in the hash table gets toggled as a tombstone.

-   Logging: MM_LOG environment variable makes the per call log optional. 

-   All logs and cleanup report output goes to `<name>_<pid>.log`, this makes the monitor still report for programs like "ls" that close stderr before the report. If the monitor fails to create/open the log file, an error message is printed to stderr and everything is outputed to stderr which can cause no report being printed for programs that close the stderr like `ls`, `cat` etc.. 

December 16:
-   Failed allocations: failed `malloc`, `calloc`, and `realloc` used to insert NULL into the hashtable and log fake allocations. Now they print `(*) FAILED ... ALLOCATION` here <...> standing for whatever function was used to allocate. And it inserts nothing in the table now.

-   realloc(p,0): glibc frees p and returns NULL by default, which is a success, but the failure check caught it first so the pointer p became a false leak, now this is fixed by checking `bytes == 0` before the check.

-   I made back then a nonsensical mistake where `realloc_log` and `calloc_log` was declared as static variables in the wrapper functions, because of this when realloc(p,0) is called it triggered a double free when MM_FREE is set to 1. This issue is now fixed. Both variables are now normal locals.