/*
 * Test interface for the hashtable toolkit elements.
 *
 * Copyright (C) 1999-2020 J.M. Heisz.  All Rights Reserved.
 * See the LICENSE file accompanying the distribution your rights to use
 * this software.
 */
#include "hash.h"
#include "mem.h"

/**
 * Main testing entry point.  Just a bunch of manipulations of the hashtable
 * codepoints.
 */
int main(int argc, char **argv) {
    /* At some point, put the MTraq testcase identifiers in here */

    /* Snag some bits from the original JEMCC implementation */
    char bigTable[1024][64], *origKey, *origObj, *val, *cmp;
    char bigKey[5001], bigUpperKey[5001];
    WXHashTable hashTable, dupHashTable;
    WXDictionary dict, dupDict;
    int idx, idy, isSet[1024];
    char churnKeys[100][32];
    uint32_t hashCode;

    /* Really fill a hashtable */
    if (!WXHash_InitTable(&hashTable, -1)) {
        (void) fprintf(stderr, "Error: unexpected memory failure\n");
        exit(1);
    }
    for (idx = 0; idx < 1024; idx++) {
        (void) sprintf(bigTable[idx], "entry-%d", idx);

        if (!WXHash_InsertEntry(&hashTable, bigTable[idx], bigTable[idx],
                                NULL, NULL, WXHash_StrHashFn,
                                WXHash_StrEqualsFn)) {
            (void) fprintf(stderr, "Big table insert failure\n");
            exit(1);
        }
        isSet[idx] = 1;
    }

    /* Random removals (sparse population) */
    for (idx = 0; idx < 512; idx++) {
        idy = rand() & 1023;
        if (WXHash_RemoveEntry(&hashTable, bigTable[idy],
                               (void **) &origKey, (void **) &origObj,
                               WXHash_StrHashFn, WXHash_StrEqualsFn)) {
            if (!isSet[idy]) {
                (void) fprintf(stderr, "Remove for non-existent entry?\n");
                exit(1);
            }
            if ((origKey != bigTable[idy]) || (origObj != bigTable[idy])) {
                (void) fprintf(stderr, "Incorrect orig remove return\n");
                exit(1);
            }
            isSet[idy] = 0;
        } else {
            if (isSet[idy]) {
                (void) fprintf(stderr, "No remove for existent entry?\n");
                exit(1);
            }
        }
    }

    /* Refill with replace... */
    for (idx = 0; idx < 1024; idx++) {
        if (!WXHash_PutEntry(&hashTable, bigTable[idx], bigTable[idx],
                             (void **) &origKey, (void **) &origObj,
                             WXHash_StrHashFn, WXHash_StrEqualsFn)) {
            (void) fprintf(stderr, "Big table (partial) put failed\n");
            exit(1);
        }
        if ((origKey == NULL) && (origObj == NULL)) {
            if (isSet[idx]) {
                (void) fprintf(stderr, "No return for entry replacement?\n");
                exit(1);
            }
            isSet[idx] = 1;
        } else if ((origKey != NULL) && (origObj != NULL)) {
            if (!isSet[idx]) {
                (void) fprintf(stderr, "Replacement for empty slot?\n");
                exit(1);
            }
            if ((origKey != bigTable[idx]) || (origObj != bigTable[idx])) {
                (void) fprintf(stderr, "Mismatch in replacement value?\n");
                exit(1);
            }
        } else {
            (void) fprintf(stderr, "Partial return for replacement?\n");
            exit(1);
        }
    }

    /* And random removals again */
    for (idx = 0; idx < 512; idx++) {
        idy = rand() & 1023;
        if (WXHash_RemoveEntry(&hashTable, bigTable[idy],
                               (void **) &origKey, (void **) &origObj,
                               WXHash_StrHashFn, WXHash_StrEqualsFn)) {
            if (!isSet[idy]) {
                (void) fprintf(stderr, "Remove for non-existent entry?\n");
                exit(1);
            }
            if ((origKey != bigTable[idy]) || (origObj != bigTable[idy])) {
                (void) fprintf(stderr, "Incorrect orig remove return\n");
                exit(1);
            }
            isSet[idy] = 0;
        } else {
            if (isSet[idy]) {
                (void) fprintf(stderr, "No remove for existent entry?\n");
                exit(1);
            }
        }
    }

    /* Duplicate the table */
    if (!WXHash_Duplicate(&dupHashTable, &hashTable, NULL)) {
        (void) fprintf(stderr, "Unexpected memory failure on duplicate\n");
        exit(1);
    }

    /* Walk the tables */
    for (idx = 0; idx < 1024; idx++) {
        if (WXHash_GetFullEntry(&hashTable, bigTable[idx],
                                (void *) &origKey, (void *) &origObj,
                                WXHash_StrHashFn, WXHash_StrEqualsFn)) {
            if (!isSet[idx]) {
                (void) fprintf(stderr, "Return for non-existent entry?\n");
                exit(1);
            }
            if ((origKey != bigTable[idx]) || (origObj != bigTable[idx])) {
                (void) fprintf(stderr, "Incorrect full get return\n");
                exit(1);
            }
            if (WXHash_GetEntry(&hashTable, bigTable[idx],
                                WXHash_StrHashFn,
                                WXHash_StrEqualsFn) != origObj) {
                (void) fprintf(stderr, "Orig table get mismatch?\n");
                exit(1);
            }
            if (WXHash_GetEntry(&dupHashTable, bigTable[idx],
                                WXHash_StrHashFn,
                                WXHash_StrEqualsFn) != origObj) {
                (void) fprintf(stderr, "Dup table get mismatch?\n");
                exit(1);
            }
        } else {
            if (isSet[idy]) {
                (void) fprintf(stderr, "No return for existent entry?\n");
                exit(1);
            }
            if ((origKey != NULL) || (origObj != NULL)) {
                (void) fprintf(stderr, "Data return for non-entry?\n");
                exit(1);
            }
            if (WXHash_GetEntry(&hashTable, bigTable[idx],
                                WXHash_StrHashFn, WXHash_StrEqualsFn) != NULL) {
                (void) fprintf(stderr, "Table get data for non-entry?\n");
                exit(1);
            }
            if (WXHash_GetEntry(&dupHashTable, bigTable[idx],
                                WXHash_StrHashFn, WXHash_StrEqualsFn) != NULL) {
                (void) fprintf(stderr, "Duplicate get data for non-entry?\n");
                exit(1);
            }
        }
    }
    WXHash_Destroy(&hashTable);
    WXHash_Destroy(&dupHashTable);

    /* Repeat for the managed dictionaries */

    /* Fill it again, Sam */
    if (!WXDict_Init(&dict, -1, TRUE)) {
        (void) fprintf(stderr, "Error: unexpected memory failure\n");
        exit(1);
    }
    for (idx = 0; idx < 1024; idx++) {
        (void) sprintf(bigTable[idx], "entry-%d", idx);

        if (WXDict_InsertEntry(&dict, bigTable[idx], bigTable[idx]) != 1) {
            (void) fprintf(stderr, "Big dict insert failure\n");
            exit(1);
        }
        isSet[idx] = 1;
    }

    /* Random removals (sparse population) */
    for (idx = 0; idx < 512; idx++) {
        idy = rand() & 1023;
        if (WXDict_RemoveEntry(&dict, bigTable[idy])) {
            if (!isSet[idy]) {
                (void) fprintf(stderr, "Remove for non-existent entry?\n");
                exit(1);
            }
            isSet[idy] = 0;
        } else {
            if (isSet[idy]) {
                (void) fprintf(stderr, "No remove for existent entry?\n");
                exit(1);
            }
        }
    }

    /* Exercise the dictionary get/replace/insert models */
    for (idx = 0; idx < 512; idx++) {
        idy = rand() & 1023;
        if ((val = (char *) WXDict_GetEntry(&dict, bigTable[idy])) == NULL) {
            if (isSet[idy]) {
                (void) fprintf(stderr, "NULL get for existent entry?\n");
                exit(1);
            }
            if (WXDict_InsertEntry(&dict, bigTable[idy], bigTable[idy]) != 1) {
                (void) fprintf(stderr, "Big dict insert failure\n");
                exit(1);
            }
            if (!WXDict_PutEntry(&dict, bigTable[idy], bigTable[idy])) {
                (void) fprintf(stderr, "Big dict put failure\n");
                exit(1);
            }
            isSet[idy] = 1;
        } else {
            if (!isSet[idy]) {
                (void) fprintf(stderr, "Get for non-existent entry?\n");
                exit(1);
            }
            if (strcmp(val, bigTable[idy]) != 0) {
                (void) fprintf(stderr, "Incorrect record entry\n");
                exit(1);
            }
            if (WXDict_InsertEntry(&dict, bigTable[idy], bigTable[idy]) != -1) {
                (void) fprintf(stderr, "Insert on duplicate?\n");
                exit(1);
            }
        }
    }

    /* Duplicate, but make it case-insensitive lookup */
    if (!WXDict_Duplicate(&dupDict, &dict)) {
        (void) fprintf(stderr, "Unexpected memory failure on duplicate\n");
        exit(1);
    }
    dupDict.isCaseSensitive = FALSE;

    for (idx = 0; idx < 1024; idx++) {
        val = (char *) WXDict_GetEntry(&dict, bigTable[idx]);
        bigTable[idx][0] = 'E';
        cmp = (char *) WXDict_GetEntry(&dupDict, bigTable[idx]);

        if (((val != NULL) && (cmp == NULL)) ||
            ((val == NULL) && (cmp != NULL)) ||
            ((val != NULL) && (cmp != NULL) &&
                 (strcmp(val, cmp) != 0))) {
            (void) fprintf(stderr, "Mismatch on value?\n");
            exit(1);
        }
    }

    WXDict_Destroy(&dict);
    WXDict_Destroy(&dupDict);

    /* Test for hash reset collisions */
    (void) WXHash_InitTable(&hashTable, -1);
    for (idx = 0; idx < 1024; idx++) {
        if (!WXHash_PutEntry(&hashTable, bigTable[idx], bigTable[idx],
                             NULL, NULL, WXHash_StrHashFn,
                             WXHash_StrEqualsFn)) {
            (void) fprintf(stderr, "Insert failure prior to empty\n");
            exit(1);
        }
    }
    WXHash_Empty(&hashTable);
    for (idx = 0; idx < 1024; idx++) {
        if (WXHash_GetEntry(&hashTable, bigTable[idx], WXHash_StrHashFn,
                            WXHash_StrEqualsFn) != NULL) {
            (void) fprintf(stderr, "Found entry in emptied hashtable\n");
            exit(1);
        }
    }
    WXHash_Destroy(&hashTable);

    /* Turnover with small number of active entries should not grow mask */
    (void) WXHash_InitTable(&hashTable, -1);
    for (idx = 0; idx < 100000; idx++) {
        idy = idx % 100;
        if ((idx >= 100) &&
                (!WXHash_RemoveEntry(&hashTable, churnKeys[idy],
                                     (void **) &origKey, NULL,
                                     WXHash_StrHashFn, WXHash_StrEqualsFn) ||
                 (origKey != churnKeys[idy]))) {
            (void) fprintf(stderr, "Lost entry in table turnover\n");
            exit(1);
        }
        (void) sprintf(churnKeys[idy], "churn-%d", idx);
        if (!WXHash_InsertEntry(&hashTable, churnKeys[idy], churnKeys[idy],
                                NULL, NULL, WXHash_StrHashFn,
                                WXHash_StrEqualsFn)) {
            (void) fprintf(stderr, "Turnover insert failure\n");
            exit(1);
        }
    }
    if ((hashTable.entryCount != 100) || (hashTable.tableMask > 1023)) {
        (void) fprintf(stderr, "Bad table after turnover: %u in %u\n",
                       hashTable.entryCount, hashTable.tableMask);
        exit(1);
    }

    /* Fill and drain table, null activity should shrink table/mask */
    for (idx = 0; idx < 1024; idx++) {
        (void) WXHash_PutEntry(&hashTable, bigTable[idx], bigTable[idx],
                               NULL, NULL, WXHash_StrHashFn,
                               WXHash_StrEqualsFn);
    }
    if (hashTable.tableMask < 1124) {
        (void) fprintf(stderr, "Table did not expand?\n");
        exit(1);
    }
    for (idx = 0; idx < 1024; idx++) {
        if (!WXHash_RemoveEntry(&hashTable, bigTable[idx], NULL, NULL,
                                WXHash_StrHashFn, WXHash_StrEqualsFn)) {
            (void) fprintf(stderr, "Lost entry in table expansion\n");
            exit(1);
        }
    }
    for (idx = 0; idx < 10000; idx++) {
        (void) sprintf(bigKey, "shrink-%d", idx);
        if ((!WXHash_InsertEntry(&hashTable, bigKey, bigKey, NULL, NULL,
                                 WXHash_StrHashFn, WXHash_StrEqualsFn)) ||
                (!WXHash_RemoveEntry(&hashTable, bigKey, NULL, NULL,
                                     WXHash_StrHashFn, WXHash_StrEqualsFn))) {
            (void) fprintf(stderr, "Failure in shrink turnover\n");
            exit(1);
        }
    }
    if ((hashTable.entryCount != 100) || (hashTable.tableMask > 1023)) {
        (void) fprintf(stderr, "Table did not shrink: %u in %u\n",
                       hashTable.entryCount, hashTable.tableMask);
        exit(1);
    }

    /* Original set should still be there after all of this abuse */
    for (idx = 0; idx < 100; idx++) {
        if (WXHash_GetEntry(&hashTable, churnKeys[idx], WXHash_StrHashFn,
                            WXHash_StrEqualsFn) != churnKeys[idx]) {
            (void) fprintf(stderr, "Lost entry in table shrink\n");
            exit(1);
        }
    }
    WXHash_Destroy(&hashTable);

    /* Perl hash colliders (Ez/FY) should not collide under SipHash */
    if ((WXHash_StrHashFn("EzEzEzEz") == WXHash_StrHashFn("FYFYFYFY")) ||
            (WXHash_StrHashFn("EzEzEzEz") == WXHash_StrHashFn("EzFYEzFY"))) {
        (void) fprintf(stderr, "Predictable string hash collisions found?\n");
        exit(1);
    }

    /* Directly test the case hash (in)equality */
    if ((WXHash_StrHashFn("Content-Type") !=
                              WXHash_StrHashFn("Content-Type")) ||
            (WXHash_StrCaseHashFn("Content-Type") !=
                              WXHash_StrCaseHashFn("cONTENT-tYPE"))) {
        (void) fprintf(stderr, "Case hash inequality?\n");
        exit(1);
    }

    /* Verify that all characters in long strings are significant */
    for (idx = 0; idx < 5000; idx++) {
        bigKey[idx] = 'a' + (idx % 26);
        bigUpperKey[idx] = 'A' + (idx % 26);
    }
    bigKey[5000] = bigUpperKey[5000] = '\0';
    hashCode = WXHash_StrHashFn(bigKey);
    if (WXHash_StrCaseHashFn(bigKey) != WXHash_StrCaseHashFn(bigUpperKey)) {
        (void) fprintf(stderr, "Case hash inequality (long)?\n");
        exit(1);
    }
    for (idx = 0; idx < 5000; idx += 500) {
        /* Well, only every 500th byte but it gets the point across */
        bigKey[idx]++;
        if (WXHash_StrHashFn(bigKey) == hashCode) {
            (void) fprintf(stderr, "Long key change made no change?\n");
            exit(1);
        }
        bigKey[idx]--;
    }

    /* Just check, code relying on Perl hash consistency, X marks the spot */
    if ((WXHash_StrHashFnX("Ez") != 2399) ||
            (WXHash_StrHashFnX("EzEzEzEz") != WXHash_StrHashFnX("FYFYFYFY")) ||
            (WXHash_StrCaseHashFnX("EZ") != WXHash_StrHashFnX("ez"))) {
        (void) fprintf(stderr, "Incorrect multiplier string hash\n");
        exit(1);
    }

    (void) fprintf(stdout, "All tests passed\n");
    exit(0);
}

int hashEntryCB(WXHashTable *table, void *key, void *obj, void *userData) {
    WXHash_RemoveEntry(table, key, NULL, NULL, WXHash_StrHashFn, WXHash_StrEqualsFn);
    return ((userData == (void *) 0) ? 0 : 1);
}

#if 0
    WXHashScan(NULL, &dupHashTable, hashEntryCB, (void *) 1);
    WXHashScan(NULL, &dupHashTable, hashEntryCB, (void *) 0);
#endif
