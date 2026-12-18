/* Host heap accounting (common/census/ps5wl_heap_account.c), in the hcpu source: one set per 2 s at the sample time t (t0 = t1).  Bytes are
 * malloc_usable_size of hooked heap blocks (the executable and the Mesa DSOs built with the allocation wrappers); an owner is the gpud/Venus/virgl context
 * id a thread works for (0 = the process); a module index is the census module table's registration order, the last index of a set is "other". */
PF_KIND(HEAP_TOTAL, 0x140b, "tid=0; a=census live heap bytes; b=peak live bytes since start; c=libc in-use bytes (Sony malloc_stats_fast, 0 unavailable)")
PF_KIND(HEAP_DROPS, 0x140c, "tid=0; a=missed_lock low32 | table_full high32; b=unmatched_free low32 | site_full high32; c=thread_slots_used low32 | thread_slots_full high32; nonzero drops mean the live figures undercount")
PF_KIND(HEAP_MODULE, 0x140d, "tid=module index; a=live bytes of blocks allocated from the module; b=live blocks; c=allocation count since start")
PF_KIND(HEAP_NAME, 0x140e, "tid=module index; a=name bytes 0-7; b=name bytes 8-15; c=0; little-endian NUL-padded, 'lib' and '.so*' stripped, 16 bytes max; repeated every 30 s")
PF_KIND(HEAP_THREAD, 0x140f, "tid=thread ledger slot; a=live bytes the thread allocated and still holds; b=its peak live bytes; c=owner low32 | role high32 (pf THR_CPU role ID, 0 unknown)")
PF_KIND(HEAP_THREAD_FLOW, 0x1410, "tid=thread ledger slot; a=allocations since start; b=allocated bytes since start; c=bytes of its blocks freed by another thread")
PF_KIND(HEAP_OWNER, 0x1411, "tid=owner id; a=live bytes of all its threads; b=peak of that sum seen at a sample; c=thread count low32 | allocation count high32")
PF_KIND(HEAP_SITE, 0x1412, "tid=rank by live bytes; a=pc0 module index<<48 | offset; b=pc1 module index<<48 | offset; c=live bytes; module index 0xffff: unresolved, the field is the raw pc")
