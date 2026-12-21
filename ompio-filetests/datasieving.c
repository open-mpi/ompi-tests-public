/*
** Regression test for Open MPI issue #15039:
** mca_fbtl_posix_pwritev_datasieving wrote uninitialised memory into holes
** between write segments and corrupted holes in second-and-later chunks.
**
** Each rank writes RUNS runs of RUN bytes through an MPI_Type_create_hindexed
** fileview that leaves HOLE-byte gaps between every run, then rank 0 reads the
** file back and checks that every hole byte has the expected value.
**
** Two sub-tests:
**   1. empty file  - holes past EOF must be read back as zero
**   2. filled file - holes pre-written by rank 0 must be preserved exactly
**
** The test passes MPI_Info with fbtl_posix_max_tmpbuf_size=FBTL_TMPBUF_SIZE
** to MPI_File_open to force multi-chunk data-sieving without changing any
** global MCA parameter.  Heap memory freed just before the collective write
** is poisoned with 0x55 so that any uninitialised reads from the temp buffer
** produce a detectable byte rather than zero.
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mpi.h"

#define RUNS 16
#define RUN  1024
#define HOLE 512

/* Pattern used to pre-fill the file in sub-test 2. */
#define FILL(i) (unsigned char)(0x80 | (i) % 97)

/* Passed via MPI_Info to MPI_File_open as fbtl_posix_max_tmpbuf_size.
 * Must be small enough to force multiple data-sieving chunks and must match
 * the size used in poison_heap() so that reused blocks are detectably dirty. */
#define FBTL_TMPBUF_SIZE 8192

/* Poison value: distinct from 0 (expected empty-file hole) and from the
 * FILL pattern (0x80-0xE0) and data bytes ('a'-'z', 0x61-0x7a). */
#define HEAP_POISON 0x55

/* Dirty the heap with HEAP_POISON so that the next malloc of a similar size
 * (fbtl's temp buffer) starts with known non-zero content rather than zeros.
 * Without this, an unpatched build may accidentally pass because freshly
 * mmap'd pages happen to be zero. */
static void poison_heap(void)
{
    enum { N = 16 };
    void *bufs[N];
    int i;
    for (i = 0; i < N; i++) {
        bufs[i] = malloc(FBTL_TMPBUF_SIZE);
        if (bufs[i]) memset(bufs[i], HEAP_POISON, FBTL_TMPBUF_SIZE);
    }
    for (i = 0; i < N; i++) free(bufs[i]);
}

static int run_subtest(MPI_Comm comm, int root, const char *filename, int filled)
{
    int rank, size;
    MPI_Comm_rank(comm, &rank);
    MPI_Comm_size(comm, &size);

    long stride = RUN + HOLE;
    long span   = (long)size * RUNS * stride;

    char     *buf     = malloc((long)RUNS * RUN);
    int      *lengths = malloc(RUNS * sizeof(int));
    MPI_Aint *places  = malloc(RUNS * sizeof(MPI_Aint));
    if (!buf || !lengths || !places) {
        free(buf); free(lengths); free(places);
        return 1;
    }
    memset(buf, 'a' + rank % 26, (long)RUNS * RUN);

    for (int r = 0; r < RUNS; r++) {
        lengths[r] = RUN;
        places[r]  = (MPI_Aint)((long)(r * size + rank) * stride);
    }

    MPI_Datatype view;
    MPI_Type_create_hindexed(RUNS, lengths, places, MPI_BYTE, &view);
    MPI_Type_commit(&view);

    if (rank == root) MPI_File_delete((char *)filename, MPI_INFO_NULL);
    MPI_Barrier(comm);

    /* Request a small temp-buffer size via MPI_Info so data sieving is forced
     * to process multiple chunks without touching any global MCA parameter. */
    MPI_Info info;
    MPI_Info_create(&info);
    MPI_Info_set(info, "fbtl_posix_max_tmpbuf_size", "8192");

    MPI_File fh;
    MPI_File_open(comm, (char *)filename,
                  MPI_MODE_CREATE | MPI_MODE_RDWR, info, &fh);
    MPI_Info_free(&info);

    if (filled && rank == root) {
        unsigned char *ee = malloc(span);
        for (long i = 0; i < span; i++) ee[i] = FILL(i);
        MPI_File_write_at(fh, 0, ee, (int)span, MPI_BYTE, MPI_STATUS_IGNORE);
        free(ee);
    }
    MPI_File_sync(fh);
    MPI_Barrier(comm);
    MPI_File_sync(fh);

    MPI_File_set_view(fh, 0, MPI_BYTE, view, "native", MPI_INFO_NULL);

    /* Poison the heap immediately before the collective write.  fbtl_posix
     * malloc()s a temp buffer for data sieving; if it reuses this memory and
     * does not fully initialise it from disk, the holes read back as 0x55. */
    poison_heap();

    MPI_File_write_all(fh, buf, RUNS * RUN, MPI_BYTE, MPI_STATUS_IGNORE);
    MPI_File_close(&fh);

    int localret = 0;
    if (rank == root) {
        unsigned char *b = calloc(span, 1);
        FILE *f = fopen(filename, "rb");
        if (!f) {
            localret = 1;
        } else {
            long got = (long)fread(b, 1, span, f);
            fclose(f);
            for (long i = 0; i < got; i++) {
                if (i % stride >= RUN) {
                    /* hole byte */
                    unsigned char expected = filled ? FILL(i) : 0;
                    if (b[i] != expected) { localret = 1; break; }
                } else {
                    /* data byte written by rank (i/stride) % size */
                    unsigned char expected =
                        (unsigned char)('a' + (i / stride) % size % 26);
                    if (b[i] != expected) { localret = 1; break; }
                }
            }
        }
        free(b);
    }

    int globalret;
    MPI_Reduce(&localret, &globalret, 1, MPI_INT, MPI_MAX, root, comm);

    MPI_Type_free(&view);
    free(buf); free(lengths); free(places);

    return (rank == root) ? globalret : 0;
}

int datasieving_test ( MPI_Comm comm, int root )
{
    int rank, total = 0;
    MPI_Comm_rank(comm, &rank);

    static const char *filename = "datasieving_holes.out";

    if (rank == root)
        printf("    write_all with holes, empty file.......");
    int ret = run_subtest(comm, root, filename, 0);
    if (rank == root) {
        if (ret == 0) printf("working\n");
        else { printf("false\n"); total++; }
    }

    if (rank == root)
        printf("    write_all with holes, prefilled file...");
    ret = run_subtest(comm, root, filename, 1);
    if (rank == root) {
        if (ret == 0) printf("working\n");
        else { printf("false\n"); total++; }
    }

    if (rank == root)
        MPI_File_delete((char *)filename, MPI_INFO_NULL);

    return total;
}
