/*
 * Generic hashtable implementation, with pluggable hashing algorithms.
 *
 * Copyright (C) 1999-2026 J.M. Heisz.  All Rights Reserved.
 * See the LICENSE file accompanying the distribution your rights to use
 * this software.
 */
#include <ctype.h>
#include <stdatomic.h>
#include <sys/random.h>
#include <time.h>
#include "hash.h"
#include "mem.h"

/* Internal object to represent a hashtable entry */
struct WXHashEntry {
    /* The hashcode as computed from key, save recomputation */
    uint32_t hashCode;

    /* Associated key and object instances for the entry */
    void *key, *object;
};

/* Convenience macro for (re)allocation */
#define ENTRY_ALLOC(cnt) \
    (struct WXHashEntry *) WXCalloc((cnt) * sizeof(struct WXHashEntry))

/* Marker for filled but not occupied slots in the table */
static void *ResidualMarker = (void *) "xyzzy";

#define HASHSTART(table, index) ((index) & table->tableMask)
#define HASHJUMP(table, index) ((((index) % (table->tableMask - 2)) + 2) | 1)
#define HASHNEXT(table, index, jump) (((index) + (jump)) & table->tableMask)

/**
 * Initialize a hash table instance to the given number of base hash points.
 *
 * @param table Reference to an existing instance of the hashtable to be
 *              initialized (already existing entries in the table will not
 *              be cleaned up).
 * @param startSize The number of hash blocks to initially allocate in the
 *                  table.  If negative, the system default start size will be
 *                  selected.
 * @return TRUE (non-zero) if initialized, FALSE (zero) if memory error occured.
 */
int WXHash_InitTable(WXHashTable *table, int startSize) {
    int nByTwo = 1;

    /* Zero or minimal size, must be 2^n - 1 */
    if (startSize != 0) {
        if (startSize < 0x1F) startSize = 0x1F;
        while (nByTwo <= startSize) nByTwo = nByTwo << 1;
        startSize = nByTwo - 1;
    }

    /* Initialize the hash specific details */
    if (startSize != 0) {
        table->entries = ENTRY_ALLOC(startSize + 1);
        if (table->entries == NULL) return FALSE;
    } else {
        table->entries = NULL;
    }
    table->tableMask = startSize;
    table->entryCount = 0;
    table->occupied = 0;

    return TRUE;
}

/**
 * Destroy the internals of the hashtable instance.  This does not free the
 * hashtable structure itself (only the allocated content), nor does it do
 * anything with the key/object instances stored in the table.
 *
 * @param table The hashtable instance to destroy.
 */
void WXHash_Destroy(WXHashTable *table) {
    if (table->entries != NULL) WXFree(table->entries);
    table->entries = NULL;
    table->tableMask = 0;
    table->entryCount = 0;
    table->occupied = 0;
}

/**
 * Reset/empty the contents of the hashtable.  Resets the internal data as
 * if it were a newly allocated hashtable.
 *
 * @param table The hashtable instance to be emptied.  Note that this will not
 *              release any internal references.
 */
void WXHash_Empty(WXHashTable *table) {
    table->entryCount = 0;
    table->occupied = 0;
    if (table->entries != NULL) {
        (void) memset(table->entries, 0,
                      (((size_t) table->tableMask) + 1) *
                                         sizeof(struct WXHashEntry));
    }
}

/*
 * Internal routine to check table fill and rebuild if necessary.  Returns
 * TRUE or FALSE depending on allocation outcome.
 */
static int checkTableOccupancy(WXHashTable *table) {
    struct WXHashEntry *newEntries, *entry = NULL;
    uint32_t idx, index, jump, origMask, occupied = 0;

    /* First time caller on an empty allocated hashtable */
    if (table->entries == NULL) {
        table->entries = ENTRY_ALLOC(0x20);
        if (table->entries == NULL) return FALSE;
        table->tableMask = 0x1F;
        return TRUE;
    }

    /* Check for less than optimal collision fill */
    if ((table->occupied + (table->occupied >> 1)) <= table->tableMask) {
        /* No need for rebuild this time */
        return TRUE;
    }
    origMask = table->tableMask;

    /* Unlike previous, now compare active count and support compaction */
    if (table->entryCount > (table->tableMask / 3)) {
        table->tableMask = (table->tableMask << 1) | 1;
    } else {
        /* Possibly compact, full of residual markers */
        while ((table->tableMask > 0x1F) &&
                   (table->entryCount <= (table->tableMask >> 3))) {
            table->tableMask = table->tableMask >> 1;
        }
    }

    /* Allocate and repopulate (flushes debris automatically) */
    newEntries = ENTRY_ALLOC(table->tableMask + 1);
    if (newEntries == NULL) {
        table->tableMask = origMask;
        return FALSE;
    }
    for (idx = 0; idx <= origMask; idx++) {
         entry = &(table->entries[idx]);
         if ((entry->object != NULL) && (entry->object != ResidualMarker)) {
            index = HASHSTART(table, entry->hashCode);
            if (newEntries[index].object != NULL) {
                jump = HASHJUMP(table, entry->hashCode);
                do {
                    index = HASHNEXT(table, index, jump);
                } while (newEntries[index].object != NULL);
            }
            newEntries[index] = *entry;
            occupied++;
        }
    }
    WXFree(table->entries);
    table->entries = newEntries;
    table->occupied = occupied;

    return TRUE;
}

/*
 * Core method to handle the two models of hashtable entry insertion
 * (replace or collide).  See methods below for more information and
 * parameter/return code descriptions.
 */
static int pushHashEntry(WXHashTable *table, void *key, void *object,
                         void **lastKey, void **lastObject,
                         WXKeyHashFn keyHashFn, WXKeyEqualsFn keyEqualsFn,
                         int replaceFlag) {
    uint32_t index, jump, hashCode = 0;
    struct WXHashEntry *entry = NULL;
    int firstResidualIndex;

    /* Deferred initialization on first entry */
    if (table->entries == NULL) {
        if (!checkTableOccupancy(table)) return FALSE;
    }

    /* First, find a slot to be used or replaced */
    firstResidualIndex = -1;
    hashCode = (*keyHashFn)(key);
    index = HASHSTART(table, hashCode);
    if ((entry = &(table->entries[index]))->object != NULL) {
        jump = HASHJUMP(table, hashCode);
        do {
            if (entry->object == ResidualMarker) {
                if (firstResidualIndex < 0) firstResidualIndex = index;
            } else {
                if ((entry->hashCode == hashCode) &&
                    ((*keyEqualsFn)(entry->key, key))) break;
            }
            index = HASHNEXT(table, index, jump);
        } while ((entry = &(table->entries[index]))->object != NULL);
    }

    if (entry->object == NULL) {
        /* Either insert here or replace a prior residual record placeholder */
        if (firstResidualIndex < 0) {
            table->occupied++;
            entry->hashCode = hashCode;
            entry->key = key;
            entry->object = object;
            if (!checkTableOccupancy(table)) {
                /* The tables are not modified if realloc failed */
                table->occupied--;
                entry->hashCode = 0;
                entry->key = entry->object = NULL;
                return FALSE;
            }
        } else {
            entry = &(table->entries[firstResidualIndex]);
            entry->hashCode = hashCode;
            entry->key = key;
            entry->object = object;
        }
        table->entryCount++;

        /* No collision here */
        if (lastKey != NULL) *lastKey = NULL;
        if (lastObject != NULL) *lastObject = NULL;
    } else {
        /* Collision, potentially replace an already existing hash entry */
        if (lastKey != NULL) *lastKey = entry->key;
        if (lastObject != NULL) *lastObject = entry->object;
        if (replaceFlag) {
            entry->key = key;
            entry->object = object;
        } else {
            return FALSE;
        }
    }

    return TRUE;
}

/**
 * Store an object into a hashtable.  Hashtable will expand as necessary,
 * and object will replace an already existing object with an equal key
 * according to the provided hash/comparison functions.  If an existing object
 * is replaced, the associated key/object instances are not destroyed but the
 * pair is returned to allow the caller to clean up.
 *
 * @param table The hashtable to put the key->value pair into.
 * @param key The key associated with the entry.
 * @param object The object to store in the hashtable according to the given
 *               key.  Note that this hashtable implementation cannot store
 *               NULL objects, use an external fixed/static object to represent
 *               NULL value storage.
 * @param lastKey If this reference is non-NULL, the previous key is returned
 *                if the put entry replaces one in the hashtable (NULL is
 *                returned if the entry is new).
 * @param lastObject If this reference is non-NULL, the previous object is
 *                   returned if the put entry replaces one in the hashtable
 *                   (NULL is returned if the entry is new).
 * @param keyHashFn A function reference used to generate hashcode values
 *                  from the table keys.
 * @param keyEqualsFn A function reference used to compare keys in the
 *                    hashtable entries.
 * @return TRUE if the insertion was successful, FALSE if a memory allocation
 *         failure occurred.
 */
int WXHash_PutEntry(WXHashTable *table, void *key, void *object,
                    void **lastKey, void **lastObject,
                    WXKeyHashFn keyHashFn, WXKeyEqualsFn keyEqualsFn) {
    return pushHashEntry(table, key, object, lastKey, lastObject,
                         keyHashFn, keyEqualsFn, TRUE);
}

/**
 * Almost identical to the PutEntry method, this method stores an object
 * entry into a hashtable unless there already exists an entry in the
 * hashtable with an "equal" key (i.e. this method will not replace already
 * existing hashtable entries where PutEntry does).
 *
 * @param table The hashtable to insert the key->value pair into.
 * @param key The key associated with the entry.
 * @param object The object to store in the hashtable according to the given
 *               key.  Note that this hashtable implementation cannot store
 *               NULL objects, use an external fixed/static object to represent
 *               NULL value storage.
 * @param lastKey If this reference is non-NULL, the existing key is returned
 *                if the insert did not happen (no replace) (NULL is
 *                returned if the entry is new or a memory error occurred).
 * @param lastObject If this reference is non-NULL, the existing object is
 *                   returned if the insert did not happen (no replace) (NULL is
 *                   returned if the entry is new or a memory error occurred).
 * @param keyHashFn A function reference used to generate hashcode values
 *                  from the table keys.
 * @param keyEqualsFn A function reference used to compare keys in the
 *                    hashtable entries.
 * @return TRUE if the insertion was successful, FALSE if a memory allocation
 *         failure occurred or an entry already existed for the given key (check
 *         the lastKey/lastObject references to differentiate).
 */
int WXHash_InsertEntry(WXHashTable *table, void *key, void *object,
                       void **lastKey, void **lastObject,
                       WXKeyHashFn keyHashFn, WXKeyEqualsFn keyEqualsFn) {
    return pushHashEntry(table, key, object, lastKey, lastObject,
                         keyHashFn, keyEqualsFn, FALSE);
}

/* Repeated method to find the entry (or the NULL next instance) */
static struct WXHashEntry *findEntry(WXHashTable *table, void *key,
                                     WXKeyHashFn keyHashFn,
                                     WXKeyEqualsFn keyEqualsFn) {
    struct WXHashEntry *entry = NULL;
    uint32_t index, jump, hashCode;

    /* See if we can find the record in question */
    if (table->entries == NULL) return NULL;
    hashCode = (*keyHashFn)(key);
    index = HASHSTART(table, hashCode);
    if ((entry = &(table->entries[index]))->object != NULL) {
        jump = HASHJUMP(table, hashCode);
        do {
            if ((entry->object != ResidualMarker) &&
                (entry->hashCode == hashCode) &&
                ((*keyEqualsFn)(entry->key, key))) break;
            index = HASHNEXT(table, index, jump);
        } while ((entry = &(table->entries[index]))->object != NULL);
    }

    /* Note, should never be NULL but core dump immediately if it is... */
    return entry;
}

/**
 * Remove an entry from the hashtable.  This does not destroy the removed
 * object/key, only the reference to them.  The original key/object pair
 * can be returned to the caller for cleanup purposes.  NOTE: this method
 * is safe to be called within the HashScan function, as it does not perform
 * hash compaction.
 *
 * @param table The hashtable to remove the entry from.
 * @param key The key of the pair entry to be removed.  Only has to match
 *            in equality, does not have to be the exact key instance.
 * @param origKey If this reference is non-NULL and an entry is removed, the
 *                original key of the removed entry is returned here.
 * @param origObject If this reference is non-NULL and an entry is removed, the  *                   object associated with the removed entry is returned here.
 * @param keyHashFn A function reference used to generate hashcode values
 *                  from the table keys.
 * @param keyEqualsFn A function reference used to compare keys in the
 *                    hashtable entries.
 * @return TRUE if an entry was found and removed, FALSE if key is not found.
 */
int WXHash_RemoveEntry(WXHashTable *table, void *key,
                       void **origKey, void **origObject,
                       WXKeyHashFn keyHashFn, WXKeyEqualsFn keyEqualsFn) {
    struct WXHashEntry *entry = findEntry(table, key, keyHashFn, keyEqualsFn);

    /* Process appropriately based on discovery */
    if ((entry != NULL) && (entry->object != NULL)) {
        if (origKey != NULL) *origKey = entry->key;
        if (origObject != NULL) *origObject = entry->object;

        entry->key = NULL;
        entry->object = ResidualMarker;
        table->entryCount--;
    } else {
        if (origKey != NULL) *origKey = NULL;
        if (origObject != NULL) *origObject = NULL;
        return FALSE;
    }

    return TRUE;
}

/**
 * Retrieve an object from the hashtable according to the specified key.
 *
 * @param table The hashtable to retrieve the entry from.
 * @param key The key of the object to be obtained.
 * @param keyHashFn A function reference used to generate hashcode values
 *                  from the table keys.
 * @param keyEqualsFn A function reference used to compare keys in the
 *                    hashtable entries.
 * @return NULL if no object entry has a matching key, otherwise the matching
 *         object reference.
 */
void *WXHash_GetEntry(WXHashTable *table, void *key,
                      WXKeyHashFn keyHashFn, WXKeyEqualsFn keyEqualsFn) {
    /* Easy with common find */
    struct WXHashEntry *entry = findEntry(table, key, keyHashFn, keyEqualsFn);

    return (entry == NULL) ? NULL : entry->object;
}

/**
 * Similar to the HashGetEntry method, this retrieves entry information
 * for the provided key, but obtains both the object and the key associated
 * with the hashtable entry.
 *
 * @param table The hashtable to retrieve the entry from.
 * @param key The key of the object to be obtained.
 * @param retKey If non-NULL, the entry key is returned through this reference
 *               if a matching entry was found, otherwise it is set to NULL.
 * @param retObject If non-NULL, the entry object is returned through this
 *                  reference if a  matching entry was found, otherwise it is
 *                  set to NULL.
 * @param keyHashFn A function reference used to generate hashcode values
 *                  from the table keys.
 * @param keyEqualsFn A function reference used to compare keys in the
 *                    hashtable entries.
 * @return TRUE if an entry was found (and data returned), FALSE if key is not
 *         found.
 */
int WXHash_GetFullEntry(WXHashTable *table, void *key,
                        void **retKey, void **retObject,
                        WXKeyHashFn keyHashFn, WXKeyEqualsFn keyEqualsFn) {
    /* Easy with common find */
    struct WXHashEntry *entry = findEntry(table, key, keyHashFn, keyEqualsFn);

    if (entry != NULL) {
        if (retKey != NULL) *retKey = entry->key;
        if (retObject != NULL) *retObject = entry->object;
        return ((entry->object != NULL) ? TRUE : FALSE);
    } else {
        if (retKey != NULL) *retKey = NULL;
        if (retObject != NULL) *retObject = NULL;
        return FALSE;
    }
}

/**
 * Duplicate the given hashtable.  This will create copies of the internal
 * management structures of the hashtable and may possibly create duplicates
 * of the entry keys, if a duplication function is provided.  It does not
 * duplicate the object instances, only the references to the objects.
 *
 * @param dest The hashtable to copy information into, any entries in this
 *             table will be lost without any sort of cleanup.
 * @param source The hashtable containing the information to be copied.
 * @param keyDupFn If non-NULL, this function will be called to duplicate the
 *                 key instances between the tables, otherwise the original
 *                 key reference will be used.
 * @return TRUE if the hashtable was successfully duplicated, FALSE if a
 *         memory allocation failure occurred.  Note that the hashtable may
 *         be partially filled, if failure occurred during key duplication.
 */
int WXHash_Duplicate(WXHashTable *dest, WXHashTable *source,
                     WXKeyDupFn keyDupFn) {
    struct WXHashEntry *srcEntry = NULL, *dstEntry = NULL;
    uint32_t idx, index, jump;

    /* Counts accumulate as entries are copied */
    dest->tableMask = source->tableMask;
    dest->entryCount = 0;
    dest->occupied = 0;

    /* Pretty easy if duplicating empty */
    if (source->entries == NULL) {
        dest->entries = NULL;
        return TRUE;
    }

    /* Compact if appropriate, same sizing as checkOccupancy */
    while ((dest->tableMask > 0x1F) &&
               (source->entryCount <= (dest->tableMask >> 3))) {
        dest->tableMask = dest->tableMask >> 1;
    }

    /* Duplicate the hash record information, discarding residuals */
    dest->entries = ENTRY_ALLOC(dest->tableMask + 1);
    if (dest->entries == NULL) return FALSE;
    srcEntry = source->entries;
    for (idx = 0; idx <= source->tableMask; idx++) {
         if ((srcEntry->object != NULL) &&
                 (srcEntry->object != ResidualMarker)) {
             index = HASHSTART(dest, srcEntry->hashCode);
             if (dest->entries[index].object != NULL) {
                 jump = HASHJUMP(dest, srcEntry->hashCode);
                 do {
                     index = HASHNEXT(dest, index, jump);
                 } while (dest->entries[index].object != NULL);
             }
             dstEntry = &(dest->entries[index]);

             if (keyDupFn != NULL) {
                 dstEntry->key = (*keyDupFn)(srcEntry->key);
             } else {
                 dstEntry->key = srcEntry->key;
             }
             if (dstEntry->key == NULL) return FALSE;
             dstEntry->object = srcEntry->object;
             dstEntry->hashCode = srcEntry->hashCode;
             dest->entryCount++;
             dest->occupied++;
         }

         srcEntry++;
    }

    return TRUE;
}

/**
 * Scan through all entries in a hashtable, calling the specified callback
 * function for each valid hashtable entry.
 *
 * @param table The hashtable containing the entries to be scanned.
 * @param entryCB A function reference which is called for each valid entry
 *                in the hashtable.
 * @param userData A caller provided data object which is included in the
 *                 scan callback arguments.
 * @return Zero if the scan was completed, any other value indicates the scan
 *         was interrupted by the callback with the given value.
 */
int WXHash_Scan(WXHashTable *table, WXHashEntryScanCB entryCB, void *userData) {
    struct WXHashEntry *entry = table->entries;
    uint32_t tblSize = table->tableMask + 1;
    int rc;

    if (entry == NULL) return 0;
    while (tblSize > 0) {
        if ((entry->object != NULL) && (entry->object != ResidualMarker)) {
            rc = (*entryCB)(table, entry->key, entry->object, userData);
            if (rc != 0) return rc;
        }
        entry++;
        tblSize--;
    }

    return 0;
}

/* * * * * * * * * * * Convenience Hash Methods * * * * * * * * * * */

/* 16-bytes of per-process random key data for the SipHash-1-3 algorithm */
static _Atomic(uint64_t) procKeyA = 0;
static _Atomic(uint64_t) procKeyB = 0;

/* Fallback SplitMix64 'random' number generator */
static uint64_t randState;
uint64_t nextRand64() {
    uint64_t z = (randState += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

/* Atomically initialize the keys from random data */
static void initHashKeys() {
    uint64_t keys[2] = { 0, 0 }, unset;

    /* Attempt to init from the kernel generator without blocking */
    if ((getrandom(keys, sizeof(keys), GRND_NONBLOCK) < 0) &&
            (getrandom(keys, sizeof(keys), GRND_RANDOM | GRND_NONBLOCK) < 0)) {
        randState = (uint64_t) time((time_t *) NULL);
        keys[0] = nextRand64();
        keys[1] = nextRand64();
    }

    /* Atomic swap against zero, only one will fully init (against A) */
    unset = 0;
    (void) atomic_compare_exchange_strong(&procKeyB, &unset, keys[1]);
    unset = 0;
    (void) atomic_compare_exchange_strong(&procKeyA, &unset, keys[0]);
}

/* SipHash algorithm elements from the reference implementation */

#define ROTL(x, b) ((uint64_t) (((x) << (b)) | ((x) >> (64 - (b)))))

#define SIPROUND \
    v0 += v1; \
    v1 = ROTL(v1, 13); \
    v1 ^= v0; \
    v0 = ROTL(v0, 32); \
    v2 += v3; \
    v3 = ROTL(v3, 16); \
    v3 ^= v2; \
    v0 += v3; \
    v3 = ROTL(v3, 21); \
    v3 ^= v0; \
    v2 += v1; \
    v1 = ROTL(v1, 17); \
    v1 ^= v2; \
    v2 = ROTL(v2, 32)

/* Shared method to generate a SipHash-1-3 of null terminated string (w case) */
static uint32_t sipHashStr(uint8_t *ptr, int ignoreCase) {
    uint64_t keyA, keyB, v0, v1, v2, v3, word = 0, len = 0;
    uint8_t ch;

    /* Atomically key from A for single init instance */
    if ((keyA = atomic_load(&procKeyA)) == 0) {
        initHashKeys();
        keyA = atomic_load(&procKeyA);
    }
    keyB = atomic_load(&procKeyB);

    /* SipHash init constants against process random key */
    v0 = keyA ^ 0x736F6D6570736575ULL;
    v1 = keyB ^ 0x646F72616E646F6DULL;
    v2 = keyA ^ 0x6C7967656E657261ULL;
    v3 = keyB ^ 0x7465646279746573ULL;

    /* Scan string, hash in chunks of 64 bits/8 bytes */
    while (*ptr != 0) {
        ch = (uint8_t) ((ignoreCase) ? tolower(*ptr) : *ptr);
        word |= ((uint64_t) ch) << ((len & 0x07) * 8);
        ptr++;
        if (((++len) & 0x07) == 0) {
            v3 ^= word;
            /* CRounds = 1 */
            SIPROUND;
            v0 ^= word;
            word = 0;
        }
    }

    /* b in the reference algorithm but we need to count */
    word |= len << 56;
    v3 ^= word;
    SIPROUND;
    v0 ^= word;

    /* Out length is 8 bytes, DRounds = 3 */
    v2 ^= 0xFF;
    SIPROUND;
    SIPROUND;
    SIPROUND;
    v0 ^= v1 ^ v2 ^ v3;

    return (uint32_t) (v0 ^ (v0 >> 32));
}

/**
 * Convenience method for hashing null-character terminated string values.
 * Hash is only deterministic within a process, do not persist.
 *
 * @param key The string key to be hashed.
 * @return An appropriate hashcode value for the string.
 */
uint32_t WXHash_StrHashFn(void *key) {
    return sipHashStr((uint8_t *) key, FALSE);
}

/**
 * Original (Perl model) form of the string hashing method.  Fast and
 * consistent but open to external replication attack.
 *
 * @param key The string key to be hashed.
 * @return An appropriate hashcode value for the string.
 */
uint32_t WXHash_StrHashFnX(void *key) {
    /* Yup, this comes straight from the Perl hashing algorithm */
    uint8_t *ptr = (uint8_t *) key;
    uint32_t hashCode = 0;

    while (*ptr != 0) {
        hashCode = hashCode * 33 + *(ptr++);
    }

    return hashCode;
}

/**
 * Convenience method for comparing two null-character terminated strings
 * for exact (case) equality.
 *
 * @param keya The key to compare against.
 * @param keyb The key to compare to.
 * @return TRUE if the values of the two keys are equal, FALSE otherwise.
 */
int WXHash_StrEqualsFn(void *keya, void *keyb) {
    char *ptra = (char *) keya, *ptrb = (char *) keyb;

    while (*ptra != '\0') {
        if (*(ptra++) != *(ptrb++)) return FALSE;
    }
    if (*ptrb != '\0') return FALSE;

    return TRUE;
}

/**
 * Convenience method for hashing null-character terminated string values
 * without case consideration.  Hash is only deterministic within a process,
 * do not persist.
 *
 * @param key The string key to be hashed.
 * @return An appropriate hashcode value for the string.
 */
uint32_t WXHash_StrCaseHashFn(void *key) {
    return sipHashStr((uint8_t *) key, TRUE);
}

/**
 * Original (Perl model) form of the case-insensitive hashing method.  Fast
 * and consistent but open to external replication attack.
 *
 * @param key The string key to be hashed.
 * @return An appropriate hashcode value for the string.
 */
uint32_t WXHash_StrCaseHashFnX(void *key) {
    /* Yup, this comes straight from the Perl hashing algorithm, except... */
    uint8_t *ptr = (uint8_t *) key;
    uint32_t hashCode = 0;

    while (*ptr != 0) {
        hashCode = hashCode * 33 + tolower(*(ptr++));
    }

    return hashCode;
}

/**
 * Convenience method for comparing two null-character terminated strings
 * for caseless equality.
 *
 * @param keya The key to compare against.
 * @param keyb The key to compare to.
 * @return TRUE if the values of the two keys are equal, FALSE otherwise.
 */
int WXHash_StrCaseEqualsFn(void *keya, void *keyb) {
    char *ptra = (char *) keya, *ptrb = (char *) keyb;

    while (*ptra != '\0') {
        if (tolower(*(ptra++)) != tolower(*(ptrb++))) return FALSE;
    }
    if (*ptrb != '\0') return FALSE;

    return TRUE;
}

/* * * * * * * * * * * Standard Dictionary * * * * * * * * * * */

/**
 * Initialize a dictionary instance with the given number of base entries.
 *
 * @param dict Reference to an existing instance of the dictionary to be
 *             initialized (already existing entries in the table will not
 *             be cleaned up).
 * @param startSize The number of key entries to initially allocate in the
 *                  dictionary.  If negative, the system default start size
 *                  will be selected.
 * @param isCaseSensitive If TRUE, keys will be matched according to case, if
 *                        FALSE, key matches are case-insensitive (but are *not*
 *                        lower-cased).
 * @return TRUE (non-zero) if initialized, FALSE (zero) if memory error occured.
 */
int WXDict_Init(WXDictionary *dict, int startSize, int isCaseSensitive) {
    dict->isCaseSensitive = isCaseSensitive;
    return WXHash_InitTable(&(dict->base), startSize);
}

/* Handy callback to free allocated data items */
static int dictFreeScanner(WXDictionary *dict, const char *key,
                           const char *val, void *userData) {
    WXFree((void *) key); WXFree((void *) val);
    return 0;
}

/**
 * Reset/empty the contents of the dictionary.  Resets the internal data as
 * if it were a newly allocated dictionary.  All keys and values will be freed.
 *
 * @param dict The dictionary instance to be emptied.  Note that this will not
 *             release any internal references.
 */
void WXDict_Empty(WXDictionary *dict) {
    (void) WXDict_Scan(dict, dictFreeScanner, NULL);
    WXHash_Empty(&(dict->base));
}

/**
 * Store a key/value pair into a dictionary.  Tables will expand as necessary,
 * value will replace an already existing/matching key entry.  Key/value are
 * internally duplicated, existing values will be freed.
 *
 * @param dict The dictionary to put the key->value pair into.
 * @param key The key associated with the entry.
 * @param val The value to store in the dictionary according to the given
 *            key.  Note that this dictionary implementation cannot store
 *            NULL values, use an external fixed/static object to represent
 *            NULL value storage.
 * @return TRUE if the insertion was successful, FALSE if a memory allocation
 *         failure occurred.
 */
int WXDict_PutEntry(WXDictionary *dict, const char *key, const char *val) {
    void *oldKey = NULL, *oldVal = NULL;
    int rc;

    if ((key = WXStrDup(key)) == NULL) return FALSE;
    if ((val = WXStrDup(val)) == NULL) {
        WXFree((void *) key);
        return FALSE;
    }
    rc = WXHash_PutEntry(&(dict->base), (void *) key, (void *) val,
                         &oldKey, &oldVal,
                         (dict->isCaseSensitive) ? WXHash_StrHashFn :
                                                   WXHash_StrCaseHashFn,
                         (dict->isCaseSensitive) ? WXHash_StrEqualsFn :
                                                   WXHash_StrCaseEqualsFn);
    if (!rc) {
        WXFree((void *) key); WXFree((void *) val);
        return rc;
    }
    if (oldKey != NULL) WXFree(oldKey);
    if (oldVal != NULL) WXFree(oldVal);
    return rc;
}

/**
 * Almost identical to the PutEntry method, this method stores a value in the
 * dictionary unless there already exists an entry in the dictionary with an
 * "equal" key (i.e. this method will not replace already existing dictionary
 * entries where PutEntry does).  If inserted, key/value pairs are duplicated.
 *
 * @param dict The dictionary to insert the key->value pair into.
 * @param key The key associated with the entry.
 * @param val The value to store in the dictionary according to the given
 *            key.  Note that this dictionary implementation cannot store
 *            NULL values, use an external fixed/static object to represent
 *            NULL value storage.
 * @return 1 if the insertion was successful, 0 if a memory allocation failure
 *         occurred and -1 if an entry already existed for the given key.
 */
int WXDict_InsertEntry(WXDictionary *dict, const char *key, const char *val) {
    void *oldKey = NULL, *oldVal = NULL;
    int rc;

    if ((key = WXStrDup(key)) == NULL) return 0;
    if ((val = WXStrDup(val)) == NULL) {
        WXFree((void *) key);
        return 0;
    }
    rc = WXHash_InsertEntry(&(dict->base), (void *) key, (void *) val,
                            &oldKey, &oldVal,
                            (dict->isCaseSensitive) ? WXHash_StrHashFn :
                                                      WXHash_StrCaseHashFn,
                            (dict->isCaseSensitive) ? WXHash_StrEqualsFn :
                                                      WXHash_StrCaseEqualsFn);
    if (!rc) {
        WXFree((void *) key); WXFree((void *) val);
        return (oldKey == NULL) ? 0 : -1;
    }
    return 1;
}

/**
 * Remove an entry from the dictionary.  This will automatically clean up
 * the internal key/value content.  NOTE: this method is safe to be called
 * within the Scan function, as it does not perform hash compaction.
 *
 * @param dict The dictionary to remove the entry from.
 * @param key The key of the pair entry to be removed.  Only has to match
 *            in equality, does not have to be the exact key instance.
 * @return TRUE if an entry was found and removed, FALSE if key is not found.
 */
int WXDict_RemoveEntry(WXDictionary *dict, const char *key) {
    void *oldKey = NULL, *oldVal = NULL;
    int rc;

    rc = WXHash_RemoveEntry(&(dict->base), (void *) key, &oldKey, &oldVal,
                            (dict->isCaseSensitive) ? WXHash_StrHashFn :
                                                      WXHash_StrCaseHashFn,
                            (dict->isCaseSensitive) ? WXHash_StrEqualsFn :
                                                      WXHash_StrCaseEqualsFn);
    if (oldKey != NULL) WXFree(oldKey);
    if (oldVal != NULL) WXFree(oldVal);
    return rc;
}

/**
 * Retrieve a value from the dictionary according to the specified key.
 *
 * @param dict The dictionary to retrieve the entry from.
 * @param key The key of the value to be obtained.
 * @return NULL if no value is found for the matching key, otherwise the 
 *         value entry.  Note that this is a reference to the internally
 *         managed duplicate, consider it read only.
 */
const char *WXDict_GetEntry(WXDictionary *dict, const char *key) {
    return (const char *)
              WXHash_GetEntry(&(dict->base), (void *) key,
                              (dict->isCaseSensitive) ? WXHash_StrHashFn :
                                                        WXHash_StrCaseHashFn,
                              (dict->isCaseSensitive) ? WXHash_StrEqualsFn :
                                                        WXHash_StrCaseEqualsFn);
}

/* Simplest module is to just insert from the scan */
static int dictDupScanner(WXDictionary *dict, const char *key,
                          const char *val, void *userData) {
    return !WXDict_InsertEntry((WXDictionary *) userData, key, val);
}

/**
 * Duplicate the given dictionary.  This will completely duplicate the keys,
 * values and internal table instances.
 *
 * @param dest The dictionary to copy information into, any entries in this
 *             dict will be lost without any sort of cleanup.
 * @param source The dictionary containing the information to be copied.
 * @return TRUE if the dictionary was successfully duplicated, FALSE if a
 *         memory allocation failure occurred.  Note that the dictionary may
 *         be partially filled, if failure occurred during duplication.
 */
int WXDict_Duplicate(WXDictionary *dest, WXDictionary *source) {
    uint32_t count = source->base.entryCount;

    /* Size based on active only, preallocate to avoid resizing */
    if (!WXDict_Init(dest, count + (count >> 1),
                     source->isCaseSensitive)) return FALSE;
    return WXDict_Scan(source, dictDupScanner, dest) ? FALSE : TRUE;
}

/**
 * Scan through all entries in a dictionary, calling the specified callback
 * function for each valid dictionary entry.
 *
 * @param dict The dictionary containing the entries to be scanned.
 * @param entryCB A function reference which is called for each valid entry
 *                in the dictionary.
 * @param userData A caller provided data object which is included in the
 *                 scan callback arguments.
 * @return Zero if the scan was completed, any other value indicates the scan
 *         was interrupted by the callback with the given value.
 */
int WXDict_Scan(WXDictionary *dict, WXDictionaryScanCB entryCB,
                void *userData) {
    return WXHash_Scan(&(dict->base), (WXHashEntryScanCB) entryCB, userData);
}

/**
 * Destroy the internals of the dictionary instance.  This does not free the
 * dictionary structure itself, just the contained key/value/hash content.
 *
 * @param dict The dictionary instance to destroy.
 */
void WXDict_Destroy(WXDictionary *dict) {
    (void) WXDict_Scan(dict, dictFreeScanner, NULL);
    WXHash_Destroy(&(dict->base));
}
