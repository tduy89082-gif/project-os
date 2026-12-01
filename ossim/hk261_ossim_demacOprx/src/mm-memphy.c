/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 */

/* Caitoa release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 */

/*
 * PAGING based Memory Management
 * Memory physical module mm/mm-memphy.c
 */

#include "mm.h"
#include "mm64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MEMPHY_PAGESZ_ACTIVE 4096

/*
 *  MEMPHY_mv_csr - move MEMPHY cursor
 */
int MEMPHY_mv_csr(struct memphy_struct *mp, addr_t offset)
{
   int numstep = 0;

   mp->cursor = 0;
   while (numstep < offset && numstep < mp->maxsz)
   {
      /* Traverse sequentially */
      mp->cursor = (mp->cursor + 1) % mp->maxsz;
      numstep++;
   }

   return 0;
}

/*
 *  MEMPHY_seq_read - read MEMPHY device
 */
int MEMPHY_seq_read(struct memphy_struct *mp, addr_t addr, BYTE *value)
{
   if (mp == NULL)
      return -1;

   if (!mp->rdmflg)
      return -1; /* Not compatible mode for sequential read */

   MEMPHY_mv_csr(mp, addr);
   *value = (BYTE)mp->storage[addr];

   return 0;
}

/*
 *  MEMPHY_read read MEMPHY device
 */
int MEMPHY_read(struct memphy_struct *mp, addr_t addr, BYTE *value)
{
   if (mp == NULL || mp->storage == NULL)
      return -1;

   if (addr < 0 || addr >= (addr_t)mp->maxsz)
      return -1;

   if (mp->rdmflg)
      *value = mp->storage[addr];
   else /* Sequential access device */
      return MEMPHY_seq_read(mp, addr, value);

   return 0;
}

/*
 *  MEMPHY_seq_write - write MEMPHY device
 */
int MEMPHY_seq_write(struct memphy_struct *mp, addr_t addr, BYTE value)
{
   if (mp == NULL)
      return -1;

   if (!mp->rdmflg)
      return -1; /* Not compatible mode for sequential read */

   MEMPHY_mv_csr(mp, addr);
   mp->storage[addr] = value;

   return 0;
}

/*
 *  MEMPHY_write-write MEMPHY device
 */
int MEMPHY_write(struct memphy_struct *mp, addr_t addr, BYTE data)
{
   if (mp == NULL || mp->storage == NULL)
      return -1;

   if (addr < 0 || addr >= (addr_t)mp->maxsz)
      return -1;

   if (mp->rdmflg)
      mp->storage[addr] = data;
   else /* Sequential access device */
      return MEMPHY_seq_write(mp, addr, data);

   return 0;
}

/*
 *  MEMPHY_format-format MEMPHY device
 */
int MEMPHY_format(struct memphy_struct *mp, int pagesz)
{
   /* This setting come with fixed constant PAGESZ */
   addr_t numfp = mp->maxsz / pagesz;
   struct framephy_struct *newfst, *fst;
   addr_t iter = 0;

   if (numfp == 0)
      return -1;

   /* Init head of free framephy list */
   fst = malloc(sizeof(struct framephy_struct));
   fst->fpn = iter;
   fst->fp_next = NULL;
   fst->owner = NULL;
   mp->free_fp_list = fst;

   /* We have list with first element, fill in the rest num-1 element member*/
   for (iter = 1; iter < numfp; iter++)
   {
      newfst = malloc(sizeof(struct framephy_struct));
      newfst->fpn = iter;
      newfst->fp_next = NULL;
      newfst->owner = NULL;
      fst->fp_next = newfst;
      fst = newfst;
   }

   return 0;
}

int MEMPHY_get_freefp(struct memphy_struct *mp, addr_t *retfpn)
{
   struct framephy_struct *fp;

   if (mp == NULL)
      return -1;

   fp = mp->free_fp_list;
   if (fp == NULL)
      return -1;

   /* manage free frame list: take the head frame */
   *retfpn = fp->fpn;

   /* MEMPHY is iteratively used up until its exhausted
    * No garbage collector acting then it not been released */
   mp->free_fp_list = fp->fp_next;
   free(fp);

   return 0;
}

/* MEMPHY_get_freefp_range - take n frames, prefer a contiguous run */
int MEMPHY_get_freefp_range(struct memphy_struct *mp, int n, addr_t *out)
{
   struct framephy_struct *fp, *prev, *run_start, *run_prev;
   int got = 0;

   if (mp == NULL || n <= 0 || out == NULL)
      return -1;

   /* scan the free list for n consecutive fpns */
   prev = NULL;
   fp = mp->free_fp_list;
   while (fp != NULL) {
      struct framephy_struct *it = fp;
      struct framephy_struct *it_prev = prev;
      addr_t expect = fp->fpn;
      int need = n;

      got = 0;
      while (it != NULL && need > 0) {
         if (it->fpn != expect)
            break;
         expect++;
         need--;
         got++;
         it_prev = it;
         it = it->fp_next;
      }
      if (need == 0) {
         /* unlink [fp .. it_prev] and hand the frames out */
         int k = 0;
         struct framephy_struct *cur = fp;
         struct framephy_struct *after = it;
         struct framephy_struct *before = prev;
         while (cur != after) {
            struct framephy_struct *nx = cur->fp_next;
            out[k++] = cur->fpn;
            free(cur);
            cur = nx;
         }
         if (before == NULL) mp->free_fp_list = after;
         else before->fp_next = after;
         return 0;
      }
      prev = fp;
      fp = fp->fp_next;
   }
   (void)run_start; (void)run_prev;
   return -1;
}

static int cmp_addr(const void *a, const void *b)
{
   addr_t va = *(const addr_t *)a;
   addr_t vb = *(const addr_t *)b;
   if (va < vb) return -1;
   if (va > vb) return 1;
   return 0;
}

/* [TV3_ADDED_FOR_TV2_REVIEW] Contiguous physical frame allocator for kmalloc */
int MEMPHY_get_contig_freefp(struct memphy_struct *mp, int n, addr_t *out)
{
   struct framephy_struct *fp, **link;
   addr_t *arr;
   addr_t base = 0;
   int cnt = 0, i, k, found = 0;

   if (mp == NULL || n <= 0 || out == NULL || mp->free_fp_list == NULL)
      return -1;

   for (fp = mp->free_fp_list; fp != NULL; fp = fp->fp_next)
      cnt++;
   if (cnt < n)
      return -1;

   arr = (addr_t *)malloc((size_t)cnt * sizeof(addr_t));
   if (arr == NULL)
      return -1;

   i = 0;
   for (fp = mp->free_fp_list; fp != NULL; fp = fp->fp_next)
      arr[i++] = fp->fpn;

   qsort(arr, (size_t)cnt, sizeof(addr_t), cmp_addr);

   for (i = 0; i <= cnt - n; i++) {
      int ok = 1;
      for (k = 1; k < n; k++) {
         if (arr[i + k] != arr[i] + (addr_t)k) {
            ok = 0;
            break;
         }
      }
      if (ok) {
         base = arr[i];
         found = 1;
         break;
      }
   }
   free(arr);

   if (!found)
      return -1;

   for (k = 0; k < n; k++)
      out[k] = base + (addr_t)k;

   for (k = 0; k < n; k++) {
      addr_t target = base + (addr_t)k;
      link = &mp->free_fp_list;
      while (*link != NULL) {
         if ((*link)->fpn == target) {
            struct framephy_struct *dead = *link;
            *link = dead->fp_next;
            free(dead);
            break;
         }
         link = &(*link)->fp_next;
      }
   }

   return 0;
}

int MEMPHY_dump(struct memphy_struct *mp)
{
   addr_t i;
   int cnt = 0;

   if (mp == NULL || mp->storage == NULL)
      return -1;

   printf("[MEMPHY] maxsz=%llu rdmflg=%d dump:\n", (unsigned long long)mp->maxsz, mp->rdmflg);
   for (i = 0; i < mp->maxsz; i++)
   {
      if (mp->storage[i] != 0)
      {
         if (cnt % 8 == 0)
            printf("[MEMPHY] ");
         printf("%08llx:%02x ", (unsigned long long)i, (unsigned char)mp->storage[i]);
         cnt++;
         if (cnt % 8 == 0)
            printf("\n");
      }
   }
   if (cnt % 8 != 0)
      printf("\n");
   printf("[MEMPHY] %d non-zero byte(s)\n", cnt);

   return 0;
}

/* MEMPHY_limit_frames - drop every free frame whose number is >= limit.
 * Used when the frame-number field of the PTE cannot address the whole RAM.
 * Returns how many frames were removed. */
int MEMPHY_limit_frames(struct memphy_struct *mp, addr_t limit)
{
   struct framephy_struct **link, *fp;
   int dropped = 0;

   if (mp == NULL)
      return 0;

   link = &mp->free_fp_list;
   while ((fp = *link) != NULL) {
      if (fp->fpn >= limit) {
         *link = fp->fp_next;
         free(fp);
         dropped++;
      } else {
         link = &fp->fp_next;
      }
   }
   return dropped;
}

int MEMPHY_put_freefp(struct memphy_struct *mp, addr_t fpn)
{
   struct framephy_struct *fp = mp->free_fp_list;
   struct framephy_struct *newnode = malloc(sizeof(struct framephy_struct));

   /* Create new node with value fpn */
   newnode->fpn = fpn;
   newnode->owner = NULL;
   newnode->fp_next = fp;
   mp->free_fp_list = newnode;

   return 0;
}

/*
 *  Init MEMPHY struct
 */
int init_memphy(struct memphy_struct *mp, addr_t max_size, int randomflg)
{
#ifdef MM64
   const addr_t pagesz = PAGING64_PAGESZ;
#else
   const addr_t pagesz = PAGING_PAGESZ;
#endif

   /* A device smaller than one frame could never hold a page (0 frames, every
    * access would fail), so a non-zero size is rounded up to one frame. */
   if (max_size > 0 && max_size < pagesz) {
      printf("[CFG] memory device of %lu byte(s) is smaller than one %lu-byte frame: "
             "rounded up to 1 frame\n", (unsigned long)max_size, (unsigned long)pagesz);
      max_size = pagesz;
   }

   mp->storage = (BYTE *)malloc(max_size * sizeof(BYTE));
   mp->maxsz = max_size;
   memset(mp->storage, 0, max_size * sizeof(BYTE));

   mp->free_fp_list = NULL;
   mp->used_fp_list = NULL;

#ifdef MM64
   MEMPHY_format(mp, PAGING64_PAGESZ);
#else
   MEMPHY_format(mp, PAGING_PAGESZ);
#endif

   mp->rdmflg = (randomflg != 0) ? 1 : 0;

   if (!mp->rdmflg) /* Not Ramdom acess device, then it serial device*/
      mp->cursor = 0;

   return 0;
}
