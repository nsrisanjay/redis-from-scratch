# How Redis stores a list

Imagine a queue with a million small jobs. Producers append at the tail, workers pop from the head, and occasionally someone inspects the middle. **The ends change constantly. Most of the bytes sit in the middle.** Redis exploits that difference twice. It groups entries into blocks to keep edits local, then optionally compresses blocks away from the ends.

This is a source walkthrough of **Redis 8.6** for the list phase of this C++ project. Three terms describe different layers.

| Layer | Question it answers | Redis's choice |
| --- | --- | --- |
| List object | How is the whole sequence organized? | One **listpack**, or a **quicklist** linking nodes in both directions |
| Node container | What does one node hold? | **PACKED** for a listpack, **PLAIN** for one large value |
| Node encoding | How are those bytes stored right now? | **RAW** or **LZF** compressed |

`TYPE jobs` reports `list` throughout. `OBJECT ENCODING jobs` exposes the first layer. It cannot tell you which nodes are compressed. [List API](https://github.com/redis/redis/blob/8.6/src/t_list.c) · [Node definitions](https://github.com/redis/redis/blob/8.6/src/quicklist.h)

## 1. Why put several entries in each node?

```text
One node per job       [prev | A | next] ↔ [prev | B | next] ↔ [prev | C | next] …
One packed buffer      [ A B C D E F G H I J K L … ]
Quicklist              [ A B C D ] ↔ [ E F G H ] ↔ [ I J K L ] …
                         ↑ head                        ↑ tail
```

A linked list makes end edits cheap, but two pointers alone cost 16 bytes per job on a typical 64-bit machine. Separate allocations add overhead and force a scan to chase pointers. A contiguous buffer packs tiny jobs densely and lets the CPU fetch neighboring entries together. Prepending a job can shift every existing byte.

A **quicklist** is an unrolled doubly linked list. A node holding 100 jobs shares one pair of links across all 100. A prepend typically moves bytes within the head block. A full head gets a new neighbor. Larger blocks reduce allocations and pointer chasing, while smaller blocks reduce the bytes moved or decompressed for one operation. [Push and node allocation](https://github.com/redis/redis/blob/8.6/src/quicklist.c#L482-L615)

### Why older explanations mention ziplist

| Redis version | What changed | Design payoff |
| --- | --- | --- |
| [3.0](https://github.com/redis/redis/blob/3.0/src/t_list.c#L35-L64) | Small lists used a ziplist. Growth could convert the entire list to individual linked nodes. | Compact small keys, with a jump in memory cost after conversion |
| [3.2](https://github.com/redis/redis/blob/3.2/src/quicklist.h) | Quicklist linked blocks of ziplist entries. | Large lists kept the density of packed storage |
| [7.0](https://github.com/redis/redis/blob/7.0/00-RELEASENOTES#L811) | Listpack replaced ziplist inside quicklists. | Entry lengths became independent of neighbors |
| [7.2](https://github.com/redis/redis/blob/7.2/00-RELEASENOTES#L516) | A small list could use a listpack directly. | Tiny keys could skip the quicklist header and first node |

Older snapshots explain why ziplist code still exists. When loading a legacy quicklist, Redis validates and converts its ziplists to listpacks. [RDB loader](https://github.com/redis/redis/blob/8.6/src/rdb.c#L2500-L2571)

## 2. Inside a packed block

Both formats support walking backward through variable-size entries. **Who owns the length used for that backward step?**

```text
Ziplist    [total bytes | tail offset | count] [prevlen | encoding | data] … [FF]
                                                └─ size of previous entry

Listpack   [total bytes | count] [encoding | data | backlen] … [FF]
             4 bytes     2 bytes  └──────────────┘    │
                                  length recorded ────┘
```

**Ziplist.** The next entry records its predecessor's full size. That field takes one byte below 254 bytes and five bytes otherwise. Suppose A, B and C each occupy 250 bytes. If A grows to 254, B needs four extra bytes to describe A. Now B is 254, so C grows too. This is a *cascade update*. It requires a particular run of sizes near the boundary. [Ziplist format](https://github.com/redis/redis/blob/6.2/src/ziplist.c#L15-L68) · [Cascade algorithm](https://github.com/redis/redis/blob/6.2/src/ziplist.c#L685-L793)

**Listpack.** Each entry ends with its own variable-width `backlen`, measuring the encoded entry before the length field. Moving forward uses the encoding. Moving backward starts immediately before the current entry, decodes the previous trailer in reverse and steps over both the trailer and its recorded bytes. Changing A can still shift B and C in memory, but their length fields stay valid. [Listpack encoding and traversal](https://github.com/redis/redis/blob/8.6/src/listpack.c#L312-L509)

Here is the entire 12-byte listpack for `RPUSH jobs A 7`, in hexadecimal.

```text
0C 00 00 00 | 02 00 | 81 41 02 | 07 01 | FF
12 bytes      2 items   "A"       "7"    end
                       │  │  │    │  └─ one byte before this trailer
                       │  │  │    └──── integer 7 encoded directly
                       │  │  └───────── two bytes before this trailer
                       │  └──────────── ASCII A
                       └─────────────── short string, length 1
```

Small integers fit directly into the encoding byte. Longer values use wider integer or string encodings. Redis preserves the original bytes, so `07` stays a string and reads back as `07`. The two-byte count reserves `65535` for “unknown”, in which case the generic listpack length routine scans entries. [Encoding constants](https://github.com/redis/redis/blob/8.6/src/listpack.c#L25-L69) · [Integer parsing](https://github.com/redis/redis/blob/8.6/src/listpack.c#L140-L197)

## 3. Follow a push as the list grows

```mermaid
flowchart TD
    A["LPUSH or RPUSH"] --> B{"Key state"}
    B -->|Wrong type| E["WRONGTYPE"]
    B -->|Missing| C["Create empty listpack"]
    B -->|Listpack| D{"Would the batch exceed the target?"}
    C --> D
    D -->|No| F["Prepend or append in the listpack"]
    D -->|Yes| G["Create quicklist and reuse any nonempty listpack"]
    B -->|Quicklist| H{"Oversized value?"}
    G --> H
    H -->|Yes| I["Link a PLAIN node at this end"]
    H -->|No| J{"Room in the end PACKED node?"}
    J -->|Yes| K["Edit that listpack"]
    J -->|No| L["Link a new PACKED node"]
```

The promotion check estimates the **whole batch** before insertion. The quicklist branch then runs **per value**, in argument order. That explains why `LPUSH jobs A B` puts B first. Promotion can transfer ownership of the existing buffer without decoding each entry. [Conversion](https://github.com/redis/redis/blob/8.6/src/t_list.c#L14-L119) · [Push loop](https://github.com/redis/redis/blob/8.6/src/t_list.c#L449-L479)

- **Growth.** `list-max-listpack-size` defaults to `-2`, an 8 KiB target. Values `-1` through `-5` select 4, 8, 16, 32 and 64 KiB. Positive values limit entry count, with an additional 8 KiB safety check. Packing estimates include different overheads on different paths, so the target is approximate. A single value over the byte limit gets its own PLAIN node.
- **Shrinkage.** After a pop, Redis removes an empty node and deletes the key if the list is empty. A remaining single PACKED node can become a direct listpack when it fits half the configured limits. With the default, the shrink threshold is 4 KiB. This gap, called *hysteresis*, prevents repeated conversions when pushes and pops hover around 8 KiB.

[Configuration](https://github.com/redis/redis/blob/8.6/redis.conf#L1960-L1988) · [Sizing checks](https://github.com/redis/redis/blob/8.6/src/quicklist.c#L440-L507) · [Pop cleanup](https://github.com/redis/redis/blob/8.6/src/t_list.c#L722-L738)

## 4. What a command actually touches

```text
quicklist   count = 9 elements, len = 3 nodes, head → N0, tail → N2

             N0             N1             N2
          [A B C D]  ↔    [E F G]   ↔    [H I]
count         4              3              2
index      0 1 2 3         4 5 6          7 8
                              ↑
                         LINDEX jobs 6
```

For index 6, Redis starts at the nearer end, the tail. It skips N2 using its count of two, lands in N1 and finds G at local index 2. Even if N2 held many entries, skipping it would take one link traversal. The counts and links live outside the payload, so **skipping a compressed node requires no decompression**. [Iterator seek](https://github.com/redis/redis/blob/8.6/src/quicklist.c#L1261-L1319)

| Command | Work performed | Cost in list length |
| --- | --- | --- |
| [LLEN](https://redis.io/docs/latest/commands/llen/) | Read the cached element count | O(1) |
| [LPUSH](https://redis.io/docs/latest/commands/lpush/), RPUSH, LPOP, RPOP | Touch an end, update counts, link or unlink a node as needed | O(1) per element for fixed block limits |
| [LINDEX](https://redis.io/docs/latest/commands/lindex/) | Skip nodes, then seek within one block | O(N) worst case, O(1) at either end |
| [LRANGE](https://redis.io/docs/latest/commands/lrange/) | Seek once and stream through the inclusive stop index | O(S + K) for seek distance S and K returned entries |
| LINSERT | Search for the pivot, use available space nearby or split a packed node, then try local merges | O(N) worst case |
| LTRIM | Unlink fully discarded nodes and edit partially retained boundary blocks | O(number of removed elements) upper bound |

A constant-time end operation can still copy bytes. Prepending shifts packed entries, appending may reallocate, and removing an end node may expose a compressed neighbor. These costs explain why block size matters even when command complexity stays the same. [Split and merge](https://github.com/redis/redis/blob/8.6/src/quicklist.c#L862-L1110) · [Range deletion](https://github.com/redis/redis/blob/8.6/src/quicklist.c#L1120-L1200)

## 5. LZF keeps the ends fast and the middle compact

`list-compress-depth` defaults to **0**, which disables compression. A positive depth protects that many **nodes at each end**. With five nodes and depth 2, only the center is eligible. A direct listpack has no quicklist compression layer.

```text
depth 0     [RAW] ↔ [RAW] ↔ [RAW] ↔ [RAW] ↔ [RAW]
depth 1     [RAW] ↔ [ ? ] ↔ [ ? ] ↔ [ ? ] ↔ [RAW]
depth 2     [RAW] ↔ [RAW] ↔ [ ? ] ↔ [RAW] ↔ [RAW]
              ↑               ? = try LZF       ↑
             head                              tail
```

**What LZF does.** The compressor hashes short byte sequences to find an earlier match within the same payload. It emits literal bytes for new data and a backward distance plus length for repeated data. The decoder copies from bytes it has already produced. For example, a possible encoding of `job:123|job:123` is the literal `job:123|` followed by “go back 8 bytes and copy 7”. This illustrates the mechanism. Actual match choices depend on the compressor. [LZF encoder](https://github.com/redis/redis/blob/8.6/src/lzf_c.c) · [Decoder](https://github.com/redis/redis/blob/8.6/src/lzf_d.c)

**What Redis compresses.** Each attempt covers one node's payload, which may be a listpack or a single large value. Links, element count, container type and original size stay readable. The compressed buffer stores its own byte length. Redis skips payloads under 48 bytes and keeps the result only when it saves **more than 8 payload bytes**. Random or already compressed values can stay RAW.

```mermaid
flowchart LR
    A["RAW interior node"] --> B{"Eligible and saves over 8 bytes?"}
    B -->|Yes| C["LZF payload"]
    B -->|No| D["Keep RAW"]
    C -->|Iterator needs entries| E["Decompress and mark for recompression"]
    E -->|Iterator leaves| A
    C -->|Decompress at protected end| D
```

Compression trades CPU and temporary buffers for memory. Repetitive queues with frequent end operations are good candidates. Repeated scans through the middle pay to decode and potentially recompress every visited block. Measure memory and latency together before changing the defaults. [Compression checks](https://github.com/redis/redis/blob/8.6/src/quicklist.c#L211-L284) · [Depth and recompression](https://github.com/redis/redis/blob/8.6/src/quicklist.c#L295-L388)

## 6. Watch the representation change

Run these commands against a disposable **Redis 8.6** instance with default settings. Use a fresh `demo:jobs` key. Separate pushes let you observe promotion of the existing listpack. The 9,000-byte value goes into a PLAIN node.

```bash
redis-cli RPUSH demo:jobs A 7                         # 2
redis-cli OBJECT ENCODING demo:jobs                   # listpack
python3 -c 'import sys; sys.stdout.write("x"*9000)' | redis-cli -x RPUSH demo:jobs
redis-cli OBJECT ENCODING demo:jobs                   # quicklist
redis-cli RPOP demo:jobs >/dev/null
redis-cli OBJECT ENCODING demo:jobs                   # listpack
redis-cli LRANGE demo:jobs 0 -1                       # A, 7
redis-cli DEL demo:jobs
```

**For this C++ project**, start with `std::deque<std::string>` behind `Keyspace`. Use the same command tests for any later storage experiment. A deque already gives efficient operations at both ends. Redis's additional machinery becomes easier to evaluate once you can measure bytes per entry, time spent copying, and latency for a queue workload versus a middle-range scan.
