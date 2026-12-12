/* SPDX-License-Identifier: GPL-2.0 */
/*
 * A blt or colour-fill present (DxgkDdiPresent) in queue order: the
 * decisions only; command.c's Kick and the copy thread act on them. Plain
 * C, so that tests/present-host builds it.
 *
 * A present's DMA buffer carries no job chain. Carried out at submission,
 * it read its source while the chains submitted before it (the UMD's copy
 * into that source among them) could still be running, so the UMD waited
 * for the whole GPU before each one. Now it waits in the node's queue like
 * any submission:
 *
 * - it is carried out, on the CPU by the copy thread, once every chain
 *   submitted before it has ended (or been dropped, the GPU down or a
 *   fault), and not later: what comes after it does not hold it up;
 * - while it is carried out no chain after it starts, since one may write
 *   what it reads (the next frame's copy into the same surface), and no
 *   preemption request is answered, since a present partly carried out
 *   cannot be handed back to the scheduler;
 * - its fence completes once it is done, after the fences before it and
 *   before the ones after it.
 *
 * A present that has not reached the head of the queue is like a chain
 * that has not started: a preemption hands it back and the scheduler
 * submits it again. A reset empties the queue; the copy thread's end of a
 * present taken before it then completes nothing.
 */
#ifndef MW_PRESENT_CALC_H
#define MW_PRESENT_CALC_H

/* MW_SUBMISSION.PresentState */
#define MW_PS_NONE      0u      /* no present, or one carried out at submission */
#define MW_PS_WAITING   1u      /* behind the submissions before it */
#define MW_PS_HANDED    2u      /* at the head; the copy thread is woken for it */
#define MW_PS_RUNNING   3u      /* the copy thread took it and carries it out */
#define MW_PS_DONE      4u      /* carried out: its fence may complete */

/* What Kick does with the head of the queue while no chain runs. */
#define MW_HEAD_START       0u  /* start its next chain */
#define MW_HEAD_COMPLETE    1u  /* complete its fence and go on to the next */
#define MW_HEAD_PRESENT     2u  /* hand its present to the copy thread, then hold */
#define MW_HEAD_HOLD        3u  /* its present is being carried out: start nothing */

/* ChainsLeft: the head has a chain still to run, and the GPU is up to run
 * it. A present comes after the head's own chains, as it would after any
 * submitted before it (Render and Present make separate DMA buffers, so a
 * head has one or the other), and once handed over it holds the head
 * whatever else changes; Kick drops what chains are left when it hands
 * one over, which only happens with the GPU down. */
static inline unsigned MwHeadNext(int ChainsLeft, unsigned PresentState)
{
    if (PresentState == MW_PS_HANDED || PresentState == MW_PS_RUNNING)
        return MW_HEAD_HOLD;
    if (ChainsLeft)
        return MW_HEAD_START;
    if (PresentState == MW_PS_WAITING)
        return MW_HEAD_PRESENT;
    return MW_HEAD_COMPLETE;
}

/* The copy thread takes the head's present, once. */
static inline int MwPresentTake(unsigned *State)
{
    if (*State != MW_PS_HANDED)
        return 0;
    *State = MW_PS_RUNNING;
    return 1;
}

/* The copy thread is done with the present it took. HeadIsIt: the head of
 * the queue is still that submission (its fence, and no reset since).
 * Nonzero if it is, and its fence may now complete. */
static inline int MwPresentEnd(int HeadIsIt, unsigned *State)
{
    if (!HeadIsIt || *State != MW_PS_RUNNING)
        return 0;
    *State = MW_PS_DONE;
    return 1;
}

#endif
