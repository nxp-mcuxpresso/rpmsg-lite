/*
 * Copyright (c) 2014, Mentor Graphics Corporation
 * Copyright (c) 2015 Xilinx, Inc.
 * Copyright (c) 2016 Freescale Semiconductor, Inc.
 * Copyright 2016-2026 NXP
 * Copyright 2021 ACRIOS Systems s.r.o.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from this
 *    software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include "rpmsg_lite.h"
#include "rpmsg_platform.h"

/* Interface which is used to interact with the virtqueue layer,
 * a different interface is used, when the local processor is the MASTER
 * and when it is the REMOTE.
 */
struct virtqueue_ops
{
    void (*vq_tx)(struct virtqueue *vq, void *buffer, uint32_t len, uint16_t idx);
    void *(*vq_tx_alloc)(struct virtqueue *vq, uint32_t *len, uint16_t *idx);
    void *(*vq_rx)(struct virtqueue *vq, uint32_t *len, uint16_t *idx);
    void (*vq_rx_free)(struct virtqueue *vq, void *buffer, uint32_t len, uint16_t idx);
};

/* Zero-Copy extension macros */
#define RPMSG_STD_MSG_FROM_BUF(buf) (struct rpmsg_std_msg *)(void *)((char *)(buf)-offsetof(struct rpmsg_std_msg, data))

/**
 * @brief Safely calculate the maximum number of buffers that can fit in the shared memory
 *
 * This macro calculates how many buffers of a given size can fit in the shared memory
 * after accounting for the overhead. Returns 0 if the overhead is larger than the length.
 *
 * @param length     Total length of shared memory
 * @param overhead   Overhead size to subtract
 * @param buff_size  Size of each buffer
 *
 * @return Number of buffers that can fit, or 0 if overhead > length
 */
#define RL_CALCULATE_BUFFER_COUNT_DOWN_SAFE(length, overhead, buff_size) \
    (((length) < (overhead)) ? 0U : ((RL_WORD_ALIGN_DOWN((length) - (overhead))) / (buff_size)))

/*! @brief Maximum number of buffers allowed per virtqueue.
 *
 * This value is defined by the VirtIO specification which limits virtqueues to 32768 descriptors.
 * The limit ensures memory efficiency and prevents potential integer overflow in vring_size()
 * calculations. Any value used for RL_BUFFER_COUNT in the application must be:
 * - A power of two (2, 4, 8, 16, etc.)
 * - Less than or equal to this maximum (32768)
 * Exceeding this limit would violate the VirtIO specification and could cause unpredictable behavior.
 */
#define RL_MAX_BUFFER_COUNT (32768U)

/*! @brief Maximum allowed alignment value for virtqueues (vrings).
 *
 * This limit prevents potential integer overflow in vring_size() calculations
 * while still accommodating practical alignment requirements (up to 64KB alignment).
 * The value is large enough for page alignment needs on virtually all systems
 * but small enough to prevent numeric errors when computing memory layouts.
 */
#define RL_MAX_VRING_ALIGN (65536U)

#if !(defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1))
/* Check RL_BUFFER_COUNT and RL_BUFFER_SIZE only when RL_ALLOW_CUSTOM_SHMEM_CONFIG is not set to 1 */
#if (!RL_BUFFER_COUNT) || (RL_BUFFER_COUNT & (RL_BUFFER_COUNT - 1))
#error "RL_BUFFER_COUNT must be power of two (2, 4, ...)"
#endif

/* Add check for maximum buffer count according to VirtIO specification */
#if (RL_BUFFER_COUNT > RL_MAX_BUFFER_COUNT)
#error "RL_BUFFER_COUNT exceeds maximum allowed by VirtIO specification (32768)"
#endif

#if (VRING_ALIGN > RL_MAX_VRING_ALIGN)
#error "VRING_ALIGN exceeds maximum allowed value (65536)"
#endif

/* Buffer is formed by payload and struct rpmsg_std_hdr */
#define RL_BUFFER_SIZE_RAW (RL_BUFFER_PAYLOAD_SIZE + 16UL)

/* Auto-align to word boundary (round up to next multiple of word size) */
#define RL_BUFFER_SIZE RL_WORD_ALIGN_UP(RL_BUFFER_SIZE_RAW)

#if (!RL_BUFFER_SIZE_RAW) || (RL_BUFFER_SIZE_RAW <= 16UL)
#error "RL_BUFFER_SIZE must be more than 16 bytes." \
       "RL_BUFFER_PAYLOAD_SIZE must more than 0 bytes."
#endif
#endif /* !(defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1)) */

/* Add compile-time check to ensure RL_PLATFORM_HIGHEST_LINK_ID won't cause overflow when shifted
 * The check uses 0x7FFF (32767) as the maximum allowed value because:
 * When link_id is shifted left by 1 in RL_GET_VQ_ID: (link_id << 1)
 * The largest link_id that would still fit in a uint16_t after shifting would be 0x7FFF
 * 0x7FFF << 1 = 0xFFFE, which is still within uint16_t range
 */
#if (RL_PLATFORM_HIGHEST_LINK_ID > 0x7FFF)
    #error "RL_PLATFORM_HIGHEST_LINK_ID must be <= 0x7FFF to ensure compatibility with 16-bit VQ IDs"
#endif

/*!
 * @brief
 * Traverse the linked list of endpoints to get the one with defined address.
 *
 * @param rpmsg_lite_dev    RPMsg Lite instance
 * @param addr              Local endpoint address
 *
 * @return       RL_NULL if not found, node pointer containing the ept on success
 *
 */
static struct llist *rpmsg_lite_get_endpoint_from_addr(struct rpmsg_lite_instance *rpmsg_lite_dev, uint32_t addr)
{
    struct llist *rl_ept_lut_head;

    rl_ept_lut_head = rpmsg_lite_dev->rl_endpoints;
    while (rl_ept_lut_head != RL_NULL)
    {
        struct rpmsg_lite_endpoint *rl_ept = (struct rpmsg_lite_endpoint *)rl_ept_lut_head->data;
        if (rl_ept->addr == addr)
        {
            return rl_ept_lut_head;
        }
        rl_ept_lut_head = rl_ept_lut_head->next;
    }
    return RL_NULL;
}

/***************************************************************
   mmm    mm   m      m      mmmmm    mm     mmm  m    m  mmmm
 m"   "   ##   #      #      #    #   ##   m"   " #  m"  #"   "
 #       #  #  #      #      #mmmm"  #  #  #      #m#    "#mmm
 #       #mm#  #      #      #    #  #mm#  #      #  #m      "#
  "mmm" #    # #mmmmm #mmmmm #mmmm" #    #  "mmm" #   "m "mmm#"
****************************************************************/

/*!
 * @brief
 * Called when remote side calls virtqueue_kick()
 * at its transmit virtqueue.
 * In this callback, the buffer is read-out
 * of the rvq and user callback is called.
 *
 * @param vq  Virtqueue affected by the kick
 *
 */
static void rpmsg_lite_rx_callback(struct virtqueue *vq)
{
    struct rpmsg_std_msg *rpmsg_msg = RL_NULL;
    struct rpmsg_lite_endpoint *ept = RL_NULL;
    struct llist *node              = RL_NULL;
    uint32_t len;
    uint16_t idx;
    int32_t cb_ret;
    struct rpmsg_lite_instance *rpmsg_lite_dev = (struct rpmsg_lite_instance *)vq->priv;
#if defined(RL_ALLOW_CONSUMED_BUFFERS_NOTIFICATION) && (RL_ALLOW_CONSUMED_BUFFERS_NOTIFICATION == 1)
    uint32_t rx_freed = RL_FALSE;
#endif

    RL_ASSERT(rpmsg_lite_dev != RL_NULL);

    /* Guard against NULL dereference in release builds where RL_ASSERT is a no-op */
    if (rpmsg_lite_dev == RL_NULL)
    {
        return;
    }

#if defined(RL_USE_ENVIRONMENT_CONTEXT) && (RL_USE_ENVIRONMENT_CONTEXT == 1)
    env_lock_mutex(rpmsg_lite_dev->lock);
#endif

    /* Process the received data from remote node */
    rpmsg_msg = (struct rpmsg_std_msg *)rpmsg_lite_dev->vq_ops->vq_rx(rpmsg_lite_dev->rvq, &len, &idx);

    while (rpmsg_msg != RL_NULL)
    {
        node = rpmsg_lite_get_endpoint_from_addr(rpmsg_lite_dev, rpmsg_msg->hdr.dst);

        cb_ret = RL_RELEASE;
        /*
         * hdr.len is written by the other core: do not hand an endpoint a payload
         * that does not fit in the buffer it arrived in. The check uses the buffer
         * length the peer published in the descriptor, so it does not depend on
         * where the peer allocated the buffers or on the local buffer configuration.
         */
        if ((node != RL_NULL) && (len >= (uint32_t)sizeof(struct rpmsg_std_hdr)) &&
            ((uint32_t)rpmsg_msg->hdr.len <= (len - (uint32_t)sizeof(struct rpmsg_std_hdr))))
        {
            ept    = (struct rpmsg_lite_endpoint *)node->data;
            cb_ret = ept->rx_cb(rpmsg_msg->data, rpmsg_msg->hdr.len, rpmsg_msg->hdr.src, ept->rx_cb_data);
        }

        if (cb_ret == RL_HOLD)
        {
            rpmsg_msg->hdr.reserved.idx = idx;
        }
        else
        {
            rpmsg_lite_dev->vq_ops->vq_rx_free(rpmsg_lite_dev->rvq, rpmsg_msg, len, idx);
#if defined(RL_ALLOW_CONSUMED_BUFFERS_NOTIFICATION) && (RL_ALLOW_CONSUMED_BUFFERS_NOTIFICATION == 1)
            rx_freed = RL_TRUE;
#endif
        }
        rpmsg_msg = (struct rpmsg_std_msg *)rpmsg_lite_dev->vq_ops->vq_rx(rpmsg_lite_dev->rvq, &len, &idx);
#if defined(RL_ALLOW_CONSUMED_BUFFERS_NOTIFICATION) && (RL_ALLOW_CONSUMED_BUFFERS_NOTIFICATION == 1)
        if ((rpmsg_msg == RL_NULL) && (rx_freed == RL_TRUE))
        {
            /* Let the remote device know that some buffers have been freed */
            virtqueue_kick(rpmsg_lite_dev->rvq);
        }
#endif
    }

#if defined(RL_USE_ENVIRONMENT_CONTEXT) && (RL_USE_ENVIRONMENT_CONTEXT == 1)
    env_unlock_mutex(rpmsg_lite_dev->lock);
#endif
}

/*!
 * @brief
 * Called when remote side calls virtqueue_kick()
 * at its receive virtqueue.
 *
 * @param vq  Virtqueue affected by the kick
 *
 */
static void rpmsg_lite_tx_callback(struct virtqueue *vq)
{
    struct rpmsg_lite_instance *rpmsg_lite_dev = (struct rpmsg_lite_instance *)vq->priv;

    RL_ASSERT(rpmsg_lite_dev != RL_NULL);

    /* Guard against NULL dereference in release builds where RL_ASSERT is a no-op */
    if (rpmsg_lite_dev == RL_NULL)
    {
        return;
    }
    rpmsg_lite_dev->link_state = 1U;
    env_tx_callback(rpmsg_lite_dev->link_id);
}

/****************************************************************************

 m    m  mmmm         m    m   mm   mm   m mmmm   m      mmmmm  mm   m   mmm
 "m  m" m"  "m        #    #   ##   #"m  # #   "m #        #    #"m  # m"   "
  #  #  #    #        #mmmm#  #  #  # #m # #    # #        #    # #m # #   mm
  "mm"  #    #        #    #  #mm#  #  # # #    # #        #    #  # # #    #
   ##    #mm#"        #    # #    # #   ## #mmm"  #mmmmm mm#mm  #   ##  "mmm"
            #
 In case this processor has the REMOTE role
*****************************************************************************/
/*!
 * @brief
 * Places buffer on the virtqueue for consumption by the other side.
 *
 * @param vq      Virtqueue to use
 * @param buffer  Buffer pointer
 * @param len     Buffer length
 * @idx           Buffer index
 *
 * @return Status of function execution
 *
 */
static void vq_tx_remote(struct virtqueue *tvq, void *buffer, uint32_t len, uint16_t idx)
{
    int32_t status;

    env_cache_flush(buffer, len);

    status = virtqueue_add_consumed_buffer(tvq, idx, len);
    RL_ASSERT(status == VQUEUE_SUCCESS); /* must success here */

    /* As long as the length of the virtqueue ring buffer is not shorter
     * than the number of buffers in the pool, this function should not fail.
     * This condition is always met, so we don't need to return anything here */
}

/*!
 * @brief
 * Provides buffer to transmit messages.
 *
 * @param vq      Virtqueue to use
 * @param len     Length of returned buffer
 * @param idx     Buffer index
 *
 * return Pointer to buffer.
 */
static void *vq_tx_alloc_remote(struct virtqueue *tvq, uint32_t *len, uint16_t *idx)
{
    void *data = RL_NULL;

    data = virtqueue_get_available_buffer(tvq, idx, len);
    if (data != RL_NULL)
    {
        env_cache_invalidate(data, *len);
    }
    return data;
}

/*!
 * @brief
 * Retrieves the received buffer from the virtqueue.
 *
 * @param vq   Virtqueue to use
 * @param len  Size of received buffer
 * @param idx  Index of buffer
 *
 * @return  Pointer to received buffer
 *
 */
static void *vq_rx_remote(struct virtqueue *rvq, uint32_t *len, uint16_t *idx)
{
    void *data = RL_NULL;

    data = virtqueue_get_available_buffer(rvq, idx, len);
    if (data != RL_NULL)
    {
        env_cache_invalidate(data, *len);
    }

    return data;
}

/*!
 * @brief
 * Places the used buffer back on the virtqueue.
 *
 * @param vq   Virtqueue to use
 * @param len  Size of received buffer
 * @param idx  Index of buffer
 *
 */
static void vq_rx_free_remote(struct virtqueue *rvq, void *buffer, uint32_t len, uint16_t idx)
{
    int32_t status;
#if defined(RL_CLEAR_USED_BUFFERS) && (RL_CLEAR_USED_BUFFERS == 1)
    env_memset(buffer, 0x00, len);
    env_cache_flush(buffer, len);
#endif
    status = virtqueue_add_consumed_buffer(rvq, idx, len);
    RL_ASSERT(status == VQUEUE_SUCCESS); /* must success here */
                                         /* As long as the length of the virtqueue ring buffer is not shorter
                                          * than the number of buffers in the pool, this function should not fail.
                                          * This condition is always met, so we don't need to return anything here */
}

/****************************************************************************

 m    m  mmmm         m    m   mm   mm   m mmmm   m      mmmmm  mm   m   mmm
 "m  m" m"  "m        #    #   ##   #"m  # #   "m #        #    #"m  # m"   "
  #  #  #    #        #mmmm#  #  #  # #m # #    # #        #    # #m # #   mm
  "mm"  #    #        #    #  #mm#  #  # # #    # #        #    #  # # #    #
   ##    #mm#"        #    # #    # #   ## #mmm"  #mmmmm mm#mm  #   ##  "mmm"
            #
 In case this processor has the MASTER role
*****************************************************************************/

/*!
 * @brief
 * Places buffer on the virtqueue for consumption by the other side.
 *
 * @param tvq     Virtqueue to use
 * @param buffer  Buffer pointer
 * @param len     Buffer length
 * @param idx     Buffer index
 *
 * @return Status of function execution
 *
 */
static void vq_tx_master(struct virtqueue *tvq, void *buffer, uint32_t len, uint16_t idx)
{
    int32_t status;

    env_cache_flush(buffer, len);

    status = virtqueue_add_buffer(tvq, idx);
    RL_ASSERT(status == VQUEUE_SUCCESS); /* must success here */

    /* As long as the length of the virtqueue ring buffer is not shorter
     * than the number of buffers in the pool, this function should not fail.
     * This condition is always met, so we don't need to return anything here */
}

/*!
 * @brief
 * Provides buffer to transmit messages.
 *
 * @param tvq     Virtqueue to use
 * @param len     Length of returned buffer
 * @param idx     Buffer index
 *
 * return Pointer to buffer.
 */
static void *vq_tx_alloc_master(struct virtqueue *tvq, uint32_t *len, uint16_t *idx)
{
    void *data = RL_NULL;

    data = virtqueue_get_buffer(tvq, len, idx);
    if (data != RL_NULL)
    {
        env_cache_invalidate(data, *len);
    }

    return data;
}

/*!
 * @brief
 * Retrieves the received buffer from the virtqueue.
 *
 * @param rvq  Virtqueue to use
 * @param len  Size of received buffer
 * @param idx  Index of buffer
 *
 * @return  Pointer to received buffer
 *
 */
static void *vq_rx_master(struct virtqueue *rvq, uint32_t *len, uint16_t *idx)
{
    void *data = RL_NULL;

    data = virtqueue_get_buffer(rvq, len, idx);

    if (data != RL_NULL)
    {
        env_cache_invalidate(data, *len);
    }

    return data;
}

/*!
 * @brief
 * Places the used buffer back on the virtqueue.
 *
 * @param rvq    Virtqueue to use
 * @param buffer Buffer pointer
 * @param len    Size of received buffer
 * @param idx    Index of buffer
 *
 */
static void vq_rx_free_master(struct virtqueue *rvq, void *buffer, uint32_t len, uint16_t idx)
{
    int32_t status;
#if defined(RL_CLEAR_USED_BUFFERS) && (RL_CLEAR_USED_BUFFERS == 1)
    env_memset(buffer, 0x00, len);
    env_cache_flush(buffer, len);
#endif

    status = virtqueue_add_buffer(rvq, idx);
    RL_ASSERT(status == VQUEUE_SUCCESS); /* must success here */

    /* As long as the length of the virtqueue ring buffer is not shorter
     * than the number of buffers in the pool, this function should not fail.
     * This condition is always met, so we don't need to return anything here */
}

/* Interface used in case this processor is MASTER */
static const struct virtqueue_ops master_vq_ops = {
    vq_tx_master,
    vq_tx_alloc_master,
    vq_rx_master,
    vq_rx_free_master,
};

/* Interface used in case this processor is REMOTE */
static const struct virtqueue_ops remote_vq_ops = {
    vq_tx_remote,
    vq_tx_alloc_remote,
    vq_rx_remote,
    vq_rx_free_remote,
};

/* helper function for virtqueue notification */
static void virtqueue_notify(struct virtqueue *vq)
{
#if defined(RL_USE_ENVIRONMENT_CONTEXT) && (RL_USE_ENVIRONMENT_CONTEXT == 1)
    struct rpmsg_lite_instance *inst = vq->priv;
    platform_notify(inst->env ? env_get_platform_context(inst->env) : RL_NULL, vq->vq_queue_index);
#else
    platform_notify(vq->vq_queue_index);
#endif
}

/*************************************************

 mmmmmm mmmmm mmmmmmm        mm   m mmmmmmm     m
 #      #   "#   #           #"m  # #     #  #  #
 #mmmmm #mmm#"   #           # #m # #mmmmm" #"# #
 #      #        #           #  # # #      ## ##"
 #mmmmm #        #           #   ## #mmmmm #   #

**************************************************/
#if defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1)
struct rpmsg_lite_endpoint *rpmsg_lite_create_ept(struct rpmsg_lite_instance *rpmsg_lite_dev,
                                                  uint32_t addr,
                                                  rl_ept_rx_cb_t rx_cb,
                                                  void *rx_cb_data,
                                                  struct rpmsg_lite_ept_static_context *ept_context)
#else
struct rpmsg_lite_endpoint *rpmsg_lite_create_ept(struct rpmsg_lite_instance *rpmsg_lite_dev,
                                                  uint32_t addr,
                                                  rl_ept_rx_cb_t rx_cb,
                                                  void *rx_cb_data)
#endif
{
    struct rpmsg_lite_endpoint *rl_ept;
    struct llist *node;
    uint32_t i;

    if (rpmsg_lite_dev == RL_NULL)
    {
        return RL_NULL;
    }

    env_lock_mutex(rpmsg_lite_dev->lock);
    {
        if (addr == RL_ADDR_ANY)
        {
            /* find lowest free address */
            for (i = 1; i < 0xFFFFFFFFU; i++)
            {
                if (rpmsg_lite_get_endpoint_from_addr(rpmsg_lite_dev, i) == RL_NULL)
                {
                    addr = i;
                    break;
                }
            }
            /*
            * $Branch Coverage Justification$
            * Not able to reach the true condition,
            * not possible to use all 2^32 endpoints/addresses.
            */
            if (addr == RL_ADDR_ANY) /* GCOVR_EXCL_BR_LINE */
            {
                /* no address is free, cannot happen normally */
                /*
                 * $Line Coverage Justification$
                 * Lines never reached, not possible to use all 2^32 endpoints/addresses.
                 */
                env_unlock_mutex(rpmsg_lite_dev->lock); /* GCOVR_EXCL_LINE */
                return RL_NULL; /* GCOVR_EXCL_LINE */
            }
        }
        else
        {
            if (rpmsg_lite_get_endpoint_from_addr(rpmsg_lite_dev, addr) != RL_NULL)
            {
                /* Already exists! */
                env_unlock_mutex(rpmsg_lite_dev->lock);
                return RL_NULL;
            }
        }

#if defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1)
        if (ept_context == RL_NULL)
        {
            env_unlock_mutex(rpmsg_lite_dev->lock);
            return RL_NULL;
        }

        rl_ept = &(ept_context->ept);
        node   = &(ept_context->node);
#else
        rl_ept = env_allocate_memory(sizeof(struct rpmsg_lite_endpoint));
        if (rl_ept == RL_NULL)
        {
            env_unlock_mutex(rpmsg_lite_dev->lock);
            return RL_NULL;
        }
        node = env_allocate_memory(sizeof(struct llist));
        if (node == RL_NULL)
        {
            env_free_memory(rl_ept);
            env_unlock_mutex(rpmsg_lite_dev->lock);
            return RL_NULL;
        }
#endif /* RL_USE_STATIC_API */

        env_memset(rl_ept, 0x00, sizeof(struct rpmsg_lite_endpoint));

        rl_ept->addr       = addr;
        rl_ept->rx_cb      = rx_cb;
        rl_ept->rx_cb_data = rx_cb_data;

        node->data = rl_ept;

        add_to_list((struct llist **)&rpmsg_lite_dev->rl_endpoints, node);
    }
    env_unlock_mutex(rpmsg_lite_dev->lock);

    return rl_ept;
}
/*************************************************

 mmmmmm mmmmm mmmmmmm        mmmm   mmmmmm m
 #      #   "#   #           #   "m #      #
 #mmmmm #mmm#"   #           #    # #mmmmm #
 #      #        #           #    # #      #
 #mmmmm #        #           #mmm"  #mmmmm #mmmmm

**************************************************/

int32_t rpmsg_lite_destroy_ept(struct rpmsg_lite_instance *rpmsg_lite_dev, struct rpmsg_lite_endpoint *rl_ept)
{
    struct llist *node;

    if (rpmsg_lite_dev == RL_NULL)
    {
        return RL_ERR_PARAM;
    }

    if (rl_ept == RL_NULL)
    {
        return RL_ERR_PARAM;
    }

    env_lock_mutex(rpmsg_lite_dev->lock);
    node = rpmsg_lite_get_endpoint_from_addr(rpmsg_lite_dev, rl_ept->addr);
    if (node != RL_NULL)
    {
        remove_from_list((struct llist **)&rpmsg_lite_dev->rl_endpoints, node);
        env_unlock_mutex(rpmsg_lite_dev->lock);
#if !(defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1))
        env_free_memory(node);
        env_free_memory(rl_ept);
#endif
        return RL_SUCCESS;
    }
    else
    {
        env_unlock_mutex(rpmsg_lite_dev->lock);
        return RL_ERR_PARAM;
    }
}

/******************************************

mmmmmmm m    m          mm   mmmmm  mmmmm
   #     #  #           ##   #   "#   #
   #      ##           #  #  #mmm#"   #
   #     m""m          #mm#  #        #
   #    m"  "m        #    # #      mm#mm

*******************************************/

uint32_t rpmsg_lite_is_link_up(struct rpmsg_lite_instance *rpmsg_lite_dev)
{
    if (rpmsg_lite_dev == RL_NULL)
    {
        return 0U;
    }

    return (RL_TRUE == rpmsg_lite_dev->link_state ? RL_TRUE : RL_FALSE);
}

uint32_t rpmsg_lite_wait_for_link_up(struct rpmsg_lite_instance *rpmsg_lite_dev, uint32_t timeout)
{
    if (rpmsg_lite_dev == RL_NULL)
    {
        return 0U;
    }

    return env_wait_for_link_up(&rpmsg_lite_dev->link_state, rpmsg_lite_dev->link_id, timeout);
}

uint32_t rpmsg_lite_are_all_buffers_consumed(struct rpmsg_lite_instance *rpmsg_lite_dev)
{
    uint16_t ring_idx;
    uint16_t free_tx_buffers;

    if ((rpmsg_lite_dev == RL_NULL) || (rpmsg_lite_dev->tvq == RL_NULL) || (rpmsg_lite_dev->lock == RL_NULL))
    {
        return (uint32_t)RL_FALSE;
    }

    /* A broken TX virtqueue keeps its invalid entry pending, so the ring indices can not be trusted. */
    if (virtqueue_is_broken(rpmsg_lite_dev->tvq) == true)
    {
        return (uint32_t)RL_FALSE;
    }

    env_lock_mutex(rpmsg_lite_dev->lock);

    if (rpmsg_lite_dev->vq_ops == &master_vq_ops)
    {
        VQUEUE_INVALIDATE(&rpmsg_lite_dev->tvq->vq_ring.used->idx, sizeof(rpmsg_lite_dev->tvq->vq_ring.used->idx));
        ring_idx = rpmsg_lite_dev->tvq->vq_ring.used->idx;
        /* INT31-C: perform subtraction in unsigned 32-bit to avoid signed intermediate
         * before narrowing back to uint16_t (intentional modular ring arithmetic). */
        free_tx_buffers = (uint16_t)((uint32_t)ring_idx - (uint32_t)rpmsg_lite_dev->tvq->vq_used_cons_idx);
    }
    else if (rpmsg_lite_dev->vq_ops == &remote_vq_ops)
    {
        VQUEUE_INVALIDATE(&rpmsg_lite_dev->tvq->vq_ring.avail->idx, sizeof(rpmsg_lite_dev->tvq->vq_ring.avail->idx));
        ring_idx = rpmsg_lite_dev->tvq->vq_ring.avail->idx;
        /* INT31-C: perform subtraction in unsigned 32-bit to avoid signed intermediate
         * before narrowing back to uint16_t (intentional modular ring arithmetic). */
        free_tx_buffers = (uint16_t)((uint32_t)ring_idx - (uint32_t)rpmsg_lite_dev->tvq->vq_available_idx);
    }
    else
    {
        env_unlock_mutex(rpmsg_lite_dev->lock);
        return (uint32_t)RL_FALSE;
    }

    env_unlock_mutex(rpmsg_lite_dev->lock);

    return (uint32_t)((free_tx_buffers == rpmsg_lite_dev->tvq->vq_nentries) ? RL_TRUE : RL_FALSE);
}

/*!
 * @brief
 * Internal function to format a RPMsg compatible
 * message and sends it
 *
 * @param rpmsg_lite_dev    RPMsg Lite instance
 * @param src               Local endpoint address
 * @param dst               Remote endpoint address
 * @param data              Payload buffer
 * @param size              Size of payload, in bytes
 * @param flags             Value of flags field
 * @param timeout           Timeout in ms, 0 if nonblocking
 *
 * @return  Status of function execution, RL_SUCCESS on success
 *
 */
static int32_t rpmsg_lite_format_message(struct rpmsg_lite_instance *rpmsg_lite_dev,
                                         uint32_t src,
                                         uint32_t dst,
                                         char *data,
                                         uint32_t size,
                                         uint32_t flags,
                                         uint32_t timeout)
{
    struct rpmsg_std_msg *rpmsg_msg;
    void *buffer;
    uint16_t idx;
    uint32_t tick_count = 0U;
    uint32_t buff_len;

    if (rpmsg_lite_dev == RL_NULL)
    {
        return RL_ERR_PARAM;
    }

    if (data == RL_NULL)
    {
        return RL_ERR_PARAM;
    }

    if (rpmsg_lite_dev->link_state != RL_TRUE)
    {
        return RL_NOT_READY;
    }

    /* Lock the device to enable exclusive access to virtqueues */
    env_lock_mutex(rpmsg_lite_dev->lock);
    /* Get rpmsg buffer for sending message. */
    buffer = rpmsg_lite_dev->vq_ops->vq_tx_alloc(rpmsg_lite_dev->tvq, &buff_len, &idx);
    env_unlock_mutex(rpmsg_lite_dev->lock);

    /* A broken TX virtqueue never returns a buffer again, do not wait for one */
    if ((buffer == RL_NULL) && (virtqueue_is_broken(rpmsg_lite_dev->tvq) == true))
    {
        return RL_ERR_VQ_BROKEN;
    }

    if ((buffer == RL_NULL) && (timeout == RL_FALSE))
    {
        return RL_ERR_NO_MEM;
    }

    while (buffer == RL_NULL)
    {
        env_sleep_msec(RL_MS_PER_INTERVAL);
        env_lock_mutex(rpmsg_lite_dev->lock);
        buffer = rpmsg_lite_dev->vq_ops->vq_tx_alloc(rpmsg_lite_dev->tvq, &buff_len, &idx);
        env_unlock_mutex(rpmsg_lite_dev->lock);
        if ((buffer == RL_NULL) && (virtqueue_is_broken(rpmsg_lite_dev->tvq) == true))
        {
            return RL_ERR_VQ_BROKEN;
        }
        tick_count += (uint32_t)RL_MS_PER_INTERVAL;
        if ((tick_count >= timeout) && (buffer == RL_NULL))
        {
            return RL_ERR_NO_MEM;
        }
    }

    rpmsg_msg = (struct rpmsg_std_msg *)buffer;

    /* Initialize RPMSG header. */
    rpmsg_msg->hdr.dst   = dst;
    rpmsg_msg->hdr.src   = src;
    rpmsg_msg->hdr.len   = (uint16_t)(size & 0xFFFFU);
    rpmsg_msg->hdr.flags = (uint16_t)(flags & 0xFFFFU);

    /* Copy data to rpmsg buffer. */
    env_memcpy(rpmsg_msg->data, data, size);

    env_lock_mutex(rpmsg_lite_dev->lock);
    /* Enqueue buffer on virtqueue. */
    rpmsg_lite_dev->vq_ops->vq_tx(rpmsg_lite_dev->tvq, buffer, buff_len, idx);
    /* Let the other side know that there is a job to process. */
    virtqueue_kick(rpmsg_lite_dev->tvq);
    env_unlock_mutex(rpmsg_lite_dev->lock);

    return RL_SUCCESS;
}

int32_t rpmsg_lite_send(struct rpmsg_lite_instance *rpmsg_lite_dev,
                        struct rpmsg_lite_endpoint *ept,
                        uint32_t dst,
                        char *data,
                        uint32_t size,
                        uintptr_t timeout)
{
    if (ept == RL_NULL)
    {
        return RL_ERR_PARAM;
    }

    if (rpmsg_lite_dev == RL_NULL)
    {
        return RL_ERR_PARAM;
    }

    // FIXME : may be just copy the data size equal to buffer length and Tx it.
#if defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1)
    rpmsg_platform_shmem_config_t shmem_config;
    (void)platform_get_custom_shmem_config(rpmsg_lite_dev->link_id, &shmem_config);
    if (size > (uint32_t)shmem_config.buffer_payload_size)
#else
    if (size > (uint32_t)RL_BUFFER_PAYLOAD_SIZE)
#endif /* defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1) */
    {
        return RL_ERR_BUFF_SIZE;
    }

    return rpmsg_lite_format_message(rpmsg_lite_dev, ept->addr, dst, data, size, RL_NO_FLAGS, timeout);
}

#if defined(RL_API_HAS_ZEROCOPY) && (RL_API_HAS_ZEROCOPY == 1)

void *rpmsg_lite_alloc_tx_buffer(struct rpmsg_lite_instance *rpmsg_lite_dev, uint32_t *size, uintptr_t timeout)
{
    struct rpmsg_std_msg *rpmsg_msg;
    void *buffer;
    uint16_t idx;
    uint32_t tick_count = 0U;

    if (rpmsg_lite_dev == RL_NULL)
    {
        return RL_NULL;
    }

    if (size == RL_NULL)
    {
        return RL_NULL;
    }

    if (rpmsg_lite_dev->link_state != RL_TRUE)
    {
        *size = 0;
        return RL_NULL;
    }

    /* Lock the device to enable exclusive access to virtqueues */
    env_lock_mutex(rpmsg_lite_dev->lock);
    /* Get rpmsg buffer for sending message. */
    buffer = rpmsg_lite_dev->vq_ops->vq_tx_alloc(rpmsg_lite_dev->tvq, size, &idx);
    env_unlock_mutex(rpmsg_lite_dev->lock);

    /* A broken TX virtqueue never returns a buffer again, do not wait for one */
    if ((buffer == RL_NULL) && ((timeout == RL_FALSE) || (virtqueue_is_broken(rpmsg_lite_dev->tvq) == true)))
    {
        *size = 0;
        return RL_NULL;
    }

    while (buffer == RL_NULL)
    {
        env_sleep_msec(RL_MS_PER_INTERVAL);
        env_lock_mutex(rpmsg_lite_dev->lock);
        buffer = rpmsg_lite_dev->vq_ops->vq_tx_alloc(rpmsg_lite_dev->tvq, size, &idx);
        env_unlock_mutex(rpmsg_lite_dev->lock);
        if ((buffer == RL_NULL) && (virtqueue_is_broken(rpmsg_lite_dev->tvq) == true))
        {
            *size = 0;
            return RL_NULL;
        }
        tick_count += (uint32_t)RL_MS_PER_INTERVAL;
        if ((tick_count >= timeout) && (buffer == RL_NULL))
        {
            *size = 0;
            return RL_NULL;
        }
    }

    rpmsg_msg = (struct rpmsg_std_msg *)buffer;

    /* keep idx and totlen information for nocopy tx function */
    rpmsg_msg->hdr.reserved.idx = idx;

    /* return the maximum payload size */
    /*
     * $Branch Coverage Justification$
     * Not able to reach the false condition unless internal structs are corrupted,
     * the minimum size of rpmsg buffers is checked during the initialization.
     */
    if (*size >= sizeof(struct rpmsg_std_hdr)) /* GCOVR_EXCL_BR_LINE */
    {
        *size -= sizeof(struct rpmsg_std_hdr);
    }
    else
    {
        /* Handle the error case - size is too small for a valid message */
        /*
         * $Line Coverage Justification$
         * Lines never reached, unless internal structs are corrupted,
         * the minimum size of rpmsg buffers is checked during the initialization.
         */
        *size = 0; /* GCOVR_EXCL_LINE */
    }

    return rpmsg_msg->data;
}

int32_t rpmsg_lite_send_nocopy(struct rpmsg_lite_instance *rpmsg_lite_dev,
                               struct rpmsg_lite_endpoint *ept,
                               uint32_t dst,
                               void *data,
                               uint32_t size)
{
    struct rpmsg_std_msg *rpmsg_msg;
    uint32_t src;

    if (rpmsg_lite_dev == RL_NULL)
    {
        return RL_ERR_PARAM;
    }

    if ((ept == RL_NULL) || (data == RL_NULL))
    {
        return RL_ERR_PARAM;
    }

#if defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1)
    rpmsg_platform_shmem_config_t shmem_config;
    (void)platform_get_custom_shmem_config(rpmsg_lite_dev->link_id, &shmem_config);
    if (size > (uint32_t)shmem_config.buffer_payload_size)
#else
    if (size > (uint32_t)RL_BUFFER_PAYLOAD_SIZE)
#endif /* defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1) */
    {
        return RL_ERR_BUFF_SIZE;
    }

    if (rpmsg_lite_dev->link_state != RL_TRUE)
    {
        return RL_NOT_READY;
    }

    src = ept->addr;

    rpmsg_msg = RPMSG_STD_MSG_FROM_BUF(data);

#if defined(RL_DEBUG_CHECK_BUFFERS) && (RL_DEBUG_CHECK_BUFFERS == 1)
    /* Check that the to-be-sent buffer is in the VirtIO ring descriptors list */
    int32_t idx = rpmsg_lite_dev->tvq->vq_nentries - 1;
    while ((idx >= 0) && (rpmsg_lite_dev->tvq->vq_ring.desc[idx].addr != (uint64_t)rpmsg_msg))
    {
        idx--;
    }
    RL_ASSERT(idx >= 0);
#endif

    /* Initialize RPMSG header. */
    rpmsg_msg->hdr.dst   = dst;
    rpmsg_msg->hdr.src   = src;
    rpmsg_msg->hdr.len   = (uint16_t)(size & 0xFFFFU);
    rpmsg_msg->hdr.flags = (uint16_t)(RL_NO_FLAGS & 0xFFFFU);

    env_lock_mutex(rpmsg_lite_dev->lock);
    /* Enqueue buffer on virtqueue. */
    rpmsg_lite_dev->vq_ops->vq_tx(
        rpmsg_lite_dev->tvq, (void *)rpmsg_msg,
        (uint32_t)virtqueue_get_buffer_length(rpmsg_lite_dev->tvq, rpmsg_msg->hdr.reserved.idx),
        rpmsg_msg->hdr.reserved.idx);
    /* Let the other side know that there is a job to process. */
    virtqueue_kick(rpmsg_lite_dev->tvq);
    env_unlock_mutex(rpmsg_lite_dev->lock);

    return RL_SUCCESS;
}

/******************************************

 mmmmm  m    m          mm   mmmmm  mmmmm
 #   "#  #  #           ##   #   "#   #
 #mmmm"   ##           #  #  #mmm#"   #
 #   "m  m""m          #mm#  #        #
 #    " m"  "m        #    # #      mm#mm

 *******************************************/

int32_t rpmsg_lite_release_rx_buffer(struct rpmsg_lite_instance *rpmsg_lite_dev, void *rxbuf)
{
    struct rpmsg_std_msg *rpmsg_msg;

    if (rpmsg_lite_dev == RL_NULL)
    {
        return RL_ERR_PARAM;
    }
    if (rxbuf == RL_NULL)
    {
        return RL_ERR_PARAM;
    }

    rpmsg_msg = RPMSG_STD_MSG_FROM_BUF(rxbuf);

#if defined(RL_DEBUG_CHECK_BUFFERS) && (RL_DEBUG_CHECK_BUFFERS == 1)
    /* Check that the to-be-released buffer is in the VirtIO ring descriptors list */
    int32_t idx = rpmsg_lite_dev->rvq->vq_nentries - 1;
    while ((idx >= 0) && (rpmsg_lite_dev->rvq->vq_ring.desc[idx].addr != (uint64_t)rpmsg_msg))
    {
        idx--;
    }
    RL_ASSERT(idx >= 0);
#endif

    env_lock_mutex(rpmsg_lite_dev->lock);

    /* Return used buffer, with total length (header length + buffer size). */
    rpmsg_lite_dev->vq_ops->vq_rx_free(
        rpmsg_lite_dev->rvq, rpmsg_msg,
        (uint32_t)virtqueue_get_buffer_length(rpmsg_lite_dev->rvq, rpmsg_msg->hdr.reserved.idx),
        rpmsg_msg->hdr.reserved.idx);

#if defined(RL_ALLOW_CONSUMED_BUFFERS_NOTIFICATION) && (RL_ALLOW_CONSUMED_BUFFERS_NOTIFICATION == 1)
    /* Let the remote device know that a buffer has been freed */
    virtqueue_kick(rpmsg_lite_dev->rvq);
#endif

    env_unlock_mutex(rpmsg_lite_dev->lock);

    return RL_SUCCESS;
}

#endif /* RL_API_HAS_ZEROCOPY */

/******************************

 mmmmm  mm   m mmmmm mmmmmmm
   #    #"m  #   #      #
   #    # #m #   #      #
   #    #  # #   #      #
 mm#mm  #   ## mm#mm    #

 *****************************/
#if defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1)
struct rpmsg_lite_instance *rpmsg_lite_master_init(void *shmem_addr,
                                                   size_t shmem_length,
                                                   uint32_t link_id,
                                                   uint32_t init_flags,
                                                   struct rpmsg_lite_instance *static_context)
#elif defined(RL_USE_ENVIRONMENT_CONTEXT) && (RL_USE_ENVIRONMENT_CONTEXT == 1)
struct rpmsg_lite_instance *rpmsg_lite_master_init(
    void *shmem_addr, size_t shmem_length, uint32_t link_id, uint32_t init_flags, void *env_cfg)
#else
struct rpmsg_lite_instance *rpmsg_lite_master_init(void *shmem_addr,
                                                   size_t shmem_length,
                                                   uint32_t link_id,
                                                   uint32_t init_flags)
#endif
{
    int32_t status;
    void (*callback[2])(struct virtqueue *vq);
    const char *vq_names[2];
    struct vring_alloc_info ring_info;
    struct virtqueue *vqs[2] = {0};
    void *buffer;
    uint32_t idx, j;
    struct rpmsg_lite_instance *rpmsg_lite_dev = RL_NULL;

    if (link_id > RL_PLATFORM_HIGHEST_LINK_ID)
    {
        return RL_NULL;
    }

    if (shmem_addr == RL_NULL)
    {
        return RL_NULL;
    }

#if defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1)
    /* Get the custom shmem configuration defined per each rpmsg_lite instance
       (i.e. per each link id) from the platform layer */
    rpmsg_platform_shmem_config_t shmem_config = {0};
    if (RL_SUCCESS != platform_get_custom_shmem_config(link_id, &shmem_config))
    {
        return RL_NULL;
    }

    /* VirtIO specification limits number of buffers */
    /*
     * $Branch Coverage Justification$
     * Not able to force the application to reach the
     * (shmem_config.buffer_count > RL_MAX_BUFFER_COUNT) condition.
     * platform_get_custom_shmem_config() can be adjusted per application needs.
     * The default implementation returns shmem_config struct. members in correct ranges.
     */
    if (shmem_config.buffer_count > RL_MAX_BUFFER_COUNT) /* GCOVR_EXCL_BR_LINE */
    {
        /*
         * $Line Coverage Justification$
         * Line never reached, the default platform_get_custom_shmem_config() implementation
         * returns shmem_config struct. members in correct ranges.
         */
        return RL_NULL; /* GCOVR_EXCL_LINE */
    }

    /* Cap alignment to maximum safe value */
    /*
     * $Branch Coverage Justification$
     * Not able to force the application to reach the
     * (shmem_config.vring_align > RL_MAX_VRING_ALIGN) condition.
     * platform_get_custom_shmem_config() can be adjusted per application needs.
     * The default implementation returns shmem_config struct. members in correct ranges.
     */
    if (shmem_config.vring_align > RL_MAX_VRING_ALIGN) /* GCOVR_EXCL_BR_LINE */
    {
        /*
         * $Line Coverage Justification$
         * Line never reached, the default platform_get_custom_shmem_config() implementation
         * returns shmem_config struct. members in correct ranges.
         */
        shmem_config.vring_align = RL_MAX_VRING_ALIGN; /* GCOVR_EXCL_LINE */
    }

    /* shmem_config.buffer_count must be power of two (2, 4, ...) */
    /*
     * $Branch Coverage Justification$
     * Not able to force the application to reach the
     * (shmem_config.buffer_count & (shmem_config.buffer_count - 1U)) condition.
     * platform_get_custom_shmem_config() can be adjusted per application needs.
     * The default implementation returns shmem_config struct. members in correct ranges.
     */
    if (0U != (shmem_config.buffer_count & (shmem_config.buffer_count - 1U))) /* GCOVR_EXCL_BR_LINE */
    {
        /*
         * $Line Coverage Justification$
         * Line never reached, the default platform_get_custom_shmem_config() implementation
         * returns shmem_config struct. members in correct ranges.
         */
        return RL_NULL; /* GCOVR_EXCL_LINE */
    }

    /* buffer size must be more than 0 bytes */
    /*
     * $Branch Coverage Justification$
     * Not able to force the application to reach the condition below.
     * platform_get_custom_shmem_config() can be adjusted per application needs.
     * The default implementation returns shmem_config struct. members in correct ranges.
     */
    if (shmem_config.buffer_payload_size <= 0UL) /* GCOVR_EXCL_BR_LINE */
    {
        /*
         * $Line Coverage Justification$
         * Line never reached, the default platform_get_custom_shmem_config() implementation
         * returns shmem_config struct. members in correct ranges.
         */
        return RL_NULL; /* GCOVR_EXCL_LINE */
    }

    /*
     * $Branch Coverage Justification$
     * Not able to force the application to reach the condition below.
     * platform_get_custom_shmem_config() can be adjusted per application needs.
     * The default implementation returns shmem_config struct. members in correct ranges.
     */
    if ((2U * (uint32_t)shmem_config.buffer_count) >
        RL_CALCULATE_BUFFER_COUNT_DOWN_SAFE(shmem_length,
                                            2U * shmem_config.vring_size,
                                            (uint32_t)RL_WORD_ALIGN_UP(shmem_config.buffer_payload_size + 16UL))) /* GCOVR_EXCL_BR_LINE */
    {
        /*
         * $Line Coverage Justification$
         * Line never reached, the default platform_get_custom_shmem_config() implementation
         * returns shmem_config struct. members in correct ranges.
         */
        return RL_NULL; /* GCOVR_EXCL_LINE */
    }
#else
    if ((2U * (uint32_t)RL_BUFFER_COUNT) >
        RL_CALCULATE_BUFFER_COUNT_DOWN_SAFE(shmem_length,
                                            (uint32_t)RL_VRING_OVERHEAD,
                                            (uint32_t)RL_BUFFER_SIZE))
    {
        return RL_NULL;
    }

#endif /* defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1) */

#if defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1)
    if (static_context == RL_NULL)
    {
        return RL_NULL;
    }
    rpmsg_lite_dev = static_context;
#else
    rpmsg_lite_dev = env_allocate_memory(sizeof(struct rpmsg_lite_instance));
    if (rpmsg_lite_dev == RL_NULL)
    {
        return RL_NULL;
    }
#endif

    env_memset(rpmsg_lite_dev, 0, sizeof(struct rpmsg_lite_instance));
#if defined(RL_USE_ENVIRONMENT_CONTEXT) && (RL_USE_ENVIRONMENT_CONTEXT == 1)
    status = env_init(&rpmsg_lite_dev->env, env_cfg);
#else
    status                      = env_init();
#endif
    /*
     * $Branch Coverage Justification$
     * Not able to force the application to reach the branch with env_init() function call fail.
     */
    if (status != RL_SUCCESS) /* GCOVR_EXCL_BR_LINE */
    {
        /*
         * $Line Coverage Justification$
         * Line never reached, not able to force the application to reach this line.
         */
#if !(defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1))
        env_free_memory(rpmsg_lite_dev); /* GCOVR_EXCL_LINE */
#endif
        return RL_NULL; /* GCOVR_EXCL_LINE */
    }

    rpmsg_lite_dev->link_id = link_id;

    /*
     * Since device is RPMSG Remote so we need to manage the
     * shared buffers. Create shared memory pool to handle buffers.
     */
#if defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1)
    rpmsg_lite_dev->sh_mem_base =
        (char *)RL_WORD_ALIGN_UP((uintptr_t)(char *)shmem_addr + 2U * shmem_config.vring_size);
    rpmsg_lite_dev->sh_mem_remaining = RL_CALCULATE_BUFFER_COUNT_DOWN_SAFE(shmem_length,
                                                                           2U * shmem_config.vring_size,
                                                                           (uint32_t)RL_WORD_ALIGN_UP(shmem_config.buffer_payload_size + 16UL));
#else
    rpmsg_lite_dev->sh_mem_base = (char *)RL_WORD_ALIGN_UP((uintptr_t)(char *)shmem_addr + (uint32_t)RL_VRING_OVERHEAD);
    rpmsg_lite_dev->sh_mem_remaining = RL_CALCULATE_BUFFER_COUNT_DOWN_SAFE(shmem_length,
                                                                           (uint32_t)RL_VRING_OVERHEAD,
                                                                           (uint32_t)RL_BUFFER_SIZE);
#endif /* defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1) */
    rpmsg_lite_dev->sh_mem_total = rpmsg_lite_dev->sh_mem_remaining;

    /* Initialize names and callbacks*/
    vq_names[0]            = "rx_vq";
    vq_names[1]            = "tx_vq";
    callback[0]            = rpmsg_lite_rx_callback;
    callback[1]            = rpmsg_lite_tx_callback;
    rpmsg_lite_dev->vq_ops = &master_vq_ops;

    /* Create virtqueue for each vring. */
    for (idx = 0U; idx < 2U; idx++)
    {
#if defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1)
        ring_info.phy_addr  = (void *)(char *)((uintptr_t)(char *)RL_WORD_ALIGN_UP((uintptr_t)(char *)shmem_addr) +
                                              (uint32_t)((idx == 0U) ? (0U) : (shmem_config.vring_size)));
        ring_info.align     = shmem_config.vring_align;
        ring_info.num_descs = shmem_config.buffer_count;
#else
        ring_info.phy_addr  = (void *)(char *)((uintptr_t)(char *)RL_WORD_ALIGN_UP((uintptr_t)(char *)shmem_addr) +
                                              (uint32_t)((idx == 0U) ? (0U) : (VRING_SIZE)));
        ring_info.align     = VRING_ALIGN;
        ring_info.num_descs = RL_BUFFER_COUNT;
#endif /* defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1) */

        env_memset((void *)ring_info.phy_addr, 0x00, (uint32_t)vring_size(ring_info.num_descs, ring_info.align));

#if defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1)
        status = virtqueue_create_static((uint16_t)(RL_GET_VQ_ID(link_id, idx)), vq_names[idx], &ring_info,
                                         callback[idx], virtqueue_notify, &vqs[idx],
                                         (struct vq_static_context *)&rpmsg_lite_dev->vq_ctxt[idx]);
#else
        status = virtqueue_create((uint16_t)(RL_GET_VQ_ID(link_id, idx)), vq_names[idx], &ring_info, callback[idx],
                                  virtqueue_notify, &vqs[idx]);
#endif /* RL_USE_STATIC_API */

        if (status == RL_SUCCESS)
        {
            /* Initialize vring control block in virtqueue. */
            vq_ring_init(vqs[idx]);

            /* Disable callbacks - will be enabled by the application
             * once initialization is completed.
             */
            virtqueue_disable_cb(vqs[idx]);
        }
        else
        {
#if !(defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1))
            /* Free all already allocated memory for virtqueues */
            for (uint32_t a = 0U; a < 2U; a++)
            {
                if (RL_NULL != vqs[a])
                {
                    virtqueue_free(vqs[a]);
                }
            }
            env_free_memory(rpmsg_lite_dev);
#endif
            return RL_NULL;
        }

        /* virtqueue has reference to the RPMsg Lite instance */
        vqs[idx]->priv = (void *)rpmsg_lite_dev;
#if defined(RL_USE_ENVIRONMENT_CONTEXT) && (RL_USE_ENVIRONMENT_CONTEXT == 1)
        vqs[idx]->env = rpmsg_lite_dev->env;
#endif
        /* Only the 2 * buffer_count buffers of the shared memory pool this master allocated are valid targets */
#if defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1)
        virtqueue_set_buffer_window(vqs[idx], rpmsg_lite_dev->sh_mem_base,
                                    (uint32_t)RL_WORD_ALIGN_UP(shmem_config.buffer_payload_size + 16UL),
                                    2U * (uint32_t)shmem_config.buffer_count);
#else
        virtqueue_set_buffer_window(vqs[idx], rpmsg_lite_dev->sh_mem_base, (uint32_t)RL_BUFFER_SIZE,
                                    2U * (uint32_t)RL_BUFFER_COUNT);
#endif
    }

#if defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1)
    status = env_create_mutex((LOCK *)&rpmsg_lite_dev->lock, 1, &rpmsg_lite_dev->lock_static_ctxt);
#else
    status = env_create_mutex((LOCK *)&rpmsg_lite_dev->lock, 1);
#endif
    if (status != RL_SUCCESS)
    {
#if !(defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1))
        /* Free all already allocated memory for virtqueues */
        for (uint32_t b = 0U; b < 2U; b++)
        {
            virtqueue_free(vqs[b]);
        }
        env_free_memory(rpmsg_lite_dev);
#endif
        return RL_NULL;
    }

    // FIXME - a better way to handle this , tx for master is rx for remote and vice versa.
    rpmsg_lite_dev->tvq = vqs[1];
    rpmsg_lite_dev->rvq = vqs[0];

    for (j = 0U; j < 2U; j++)
    {
        for (idx = 0U; ((idx < vqs[j]->vq_nentries) && (idx < rpmsg_lite_dev->sh_mem_total)); idx++)
        {
            /* Initialize TX virtqueue buffers for remote device */
            /*
             * $Branch Coverage Justification$
             * Condition when (rpmsg_lite_dev->sh_mem_remaining > 0U) is not true can't be reached,
             * otherwise the input parameters checking is not implemented correctly at the beginning
             * of the initialization function and the assert is reached.
             */
            buffer = (rpmsg_lite_dev->sh_mem_remaining > 0U) ?
                         (rpmsg_lite_dev->sh_mem_base +
#if defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1)
                          (uint32_t)RL_WORD_ALIGN_UP(shmem_config.buffer_payload_size + 16UL) *
                              (rpmsg_lite_dev->sh_mem_total - rpmsg_lite_dev->sh_mem_remaining--)) :
#else
                          (uint32_t)RL_BUFFER_SIZE *
                              (rpmsg_lite_dev->sh_mem_total - rpmsg_lite_dev->sh_mem_remaining--)) :
#endif /* defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1) */
                         (RL_NULL); /* GCOVR_EXCL_BR_LINE */

            RL_ASSERT(buffer != RL_NULL);
            /* Guard against NULL dereference in release builds where RL_ASSERT is a no-op.
             * A NULL buffer here means the shared memory pool was exhausted unexpectedly;
             * clean up and fail the init rather than dereferencing it in env_memset below. */
            if (buffer == RL_NULL)
            {
                env_delete_mutex(rpmsg_lite_dev->lock);
#if !(defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1))
                for (uint32_t d = 0U; d < 2U; d++)
                {
                    virtqueue_free(vqs[d]);
                }
                env_free_memory(rpmsg_lite_dev);
#endif
                return RL_NULL;
            }
            uint32_t buff_size = 0;
#if defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1)
            buff_size = (uint32_t)RL_WORD_ALIGN_UP(shmem_config.buffer_payload_size + 16UL);
            env_memset(buffer, 0x00, buff_size);
            env_cache_flush(buffer, buff_size);
#else
            buff_size = (uint32_t)RL_BUFFER_SIZE;
            env_memset(buffer, 0x00, buff_size);
            env_cache_flush(buffer, buff_size);
#endif /* defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1) */
            if (vqs[j] == rpmsg_lite_dev->rvq)
            {
#if defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1)
                status =
                    virtqueue_fill_avail_buffers(vqs[j], buffer, (uint32_t)RL_WORD_ALIGN_UP(shmem_config.buffer_payload_size + 16UL));
#else
                status = virtqueue_fill_avail_buffers(vqs[j], buffer, (uint32_t)RL_BUFFER_SIZE);
#endif /* defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1) */
            }
            /*
             * $Branch Coverage Justification$
             * Not able to reach the false condition unless RAM is corrupted.
             */
            else if (vqs[j] == rpmsg_lite_dev->tvq) /* GCOVR_EXCL_BR_LINE */
            {
#if defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1)
                status =
                    virtqueue_fill_used_buffers(vqs[j], buffer, (uint32_t)RL_WORD_ALIGN_UP(shmem_config.buffer_payload_size + 16UL));
#else
                status = virtqueue_fill_used_buffers(vqs[j], buffer, (uint32_t)RL_BUFFER_SIZE);
#endif /* defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1) */
            }
            else
            {
                /*
                 * $Line Coverage Justification$
                 * This branch will never met unless RAM is corrupted.
                 */
                /* GCOVR_EXCL_START */
            }

            if (status != RL_SUCCESS)
            {
                /* Clean up! */
                env_delete_mutex(rpmsg_lite_dev->lock);
#if !(defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1))
                for (uint32_t c = 0U; c < 2U; c++)
                {
                    virtqueue_free(vqs[c]);
                }
                env_free_memory(rpmsg_lite_dev);
#endif
                return RL_NULL;
            }
            /* GCOVR_EXCL_STOP */
        }
    }

    /* Install ISRs */
#if defined(RL_USE_ENVIRONMENT_CONTEXT) && (RL_USE_ENVIRONMENT_CONTEXT == 1)
    env_init_interrupt(rpmsg_lite_dev->env, rpmsg_lite_dev->rvq->vq_queue_index, rpmsg_lite_dev->rvq);
    env_init_interrupt(rpmsg_lite_dev->env, rpmsg_lite_dev->tvq->vq_queue_index, rpmsg_lite_dev->tvq);
    env_disable_interrupt(rpmsg_lite_dev->env, rpmsg_lite_dev->rvq->vq_queue_index);
    env_disable_interrupt(rpmsg_lite_dev->env, rpmsg_lite_dev->tvq->vq_queue_index);
    rpmsg_lite_dev->link_state = 1U;
    env_enable_interrupt(rpmsg_lite_dev->env, rpmsg_lite_dev->rvq->vq_queue_index);
    env_enable_interrupt(rpmsg_lite_dev->env, rpmsg_lite_dev->tvq->vq_queue_index);
#else
    (void)platform_init_interrupt(rpmsg_lite_dev->rvq->vq_queue_index, rpmsg_lite_dev->rvq);
    (void)platform_init_interrupt(rpmsg_lite_dev->tvq->vq_queue_index, rpmsg_lite_dev->tvq);
    env_disable_interrupt(rpmsg_lite_dev->rvq->vq_queue_index);
    env_disable_interrupt(rpmsg_lite_dev->tvq->vq_queue_index);
    rpmsg_lite_dev->link_state = 1U;
    env_enable_interrupt(rpmsg_lite_dev->rvq->vq_queue_index);
    env_enable_interrupt(rpmsg_lite_dev->tvq->vq_queue_index);
#endif

    /*
     * Let the remote device know that Master is ready for
     * communication.
     */
    virtqueue_kick(rpmsg_lite_dev->rvq);

    return rpmsg_lite_dev;
}

#if defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1)
struct rpmsg_lite_instance *rpmsg_lite_remote_init(void *shmem_addr,
                                                   uint32_t link_id,
                                                   uint32_t init_flags,
                                                   struct rpmsg_lite_instance *static_context)
#elif defined(RL_USE_ENVIRONMENT_CONTEXT) && (RL_USE_ENVIRONMENT_CONTEXT == 1)
struct rpmsg_lite_instance *rpmsg_lite_remote_init(void *shmem_addr,
                                                   uint32_t link_id,
                                                   uint32_t init_flags,
                                                   void *env_cfg)
#else
struct rpmsg_lite_instance *rpmsg_lite_remote_init(void *shmem_addr, uint32_t link_id, uint32_t init_flags)
#endif
{
    int32_t status;
    void (*callback[2])(struct virtqueue *vq);
    const char *vq_names[2];
    struct vring_alloc_info ring_info;
    struct virtqueue *vqs[2] = {0};
    uint32_t idx;
    struct rpmsg_lite_instance *rpmsg_lite_dev = RL_NULL;

    if (link_id > RL_PLATFORM_HIGHEST_LINK_ID)
    {
        return RL_NULL;
    }

    if (shmem_addr == RL_NULL)
    {
        return RL_NULL;
    }

#if defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1)
    /* Get the custom shmem configuration defined per each rpmsg_lite instance
       (i.e. per each link id) from the platform layer */
    rpmsg_platform_shmem_config_t shmem_config = {0};
    if (RL_SUCCESS != platform_get_custom_shmem_config(link_id, &shmem_config))
    {
        return RL_NULL;
    }

    /* shmem_config.buffer_count must be power of two (2, 4, ...) */
    /*
     * $Branch Coverage Justification$
     * Not able to force the application to reach the
     * (shmem_config.buffer_count & (shmem_config.buffer_count - 1U)) condition.
     * platform_get_custom_shmem_config() can be adjusted per application needs.
     * The default implementation returns shmem_config struct. members in correct ranges.
     */
    if (0U != (shmem_config.buffer_count & (shmem_config.buffer_count - 1U)))  /* GCOVR_EXCL_BR_LINE */
    {
        /*
         * $Line Coverage Justification$
         * Line never reached, the default platform_get_custom_shmem_config() implementation
         * returns shmem_config struct. members in correct ranges.
         */
        return RL_NULL; /* GCOVR_EXCL_LINE */
    }

    /* buffer size must be more than 0 bytes */
    /*
     * $Branch Coverage Justification$
     * Not able to force the application to reach the condition below.
     * platform_get_custom_shmem_config() can be adjusted per application needs.
     * The default implementation returns shmem_config struct. members in correct ranges.
     */
    if (shmem_config.buffer_payload_size <= 0UL)  /* GCOVR_EXCL_BR_LINE */
    {
        /*
         * $Line Coverage Justification$
         * Line never reached, the default platform_get_custom_shmem_config() implementation
         * returns shmem_config struct. members in correct ranges.
         */
        return RL_NULL; /* GCOVR_EXCL_LINE */
    }
#endif /* defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1) */

#if defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1)
    if (static_context == RL_NULL)
    {
        return RL_NULL;
    }
    rpmsg_lite_dev = static_context;
#else
    rpmsg_lite_dev = env_allocate_memory(sizeof(struct rpmsg_lite_instance));
    if (rpmsg_lite_dev == RL_NULL)
    {
        return RL_NULL;
    }
#endif

    env_memset(rpmsg_lite_dev, 0, sizeof(struct rpmsg_lite_instance));

#if defined(RL_USE_ENVIRONMENT_CONTEXT) && (RL_USE_ENVIRONMENT_CONTEXT == 1)
    status = env_init(&rpmsg_lite_dev->env, env_cfg);
#else
    status                      = env_init();
#endif

    /*
     * $Branch Coverage Justification$
     * Not able to force the application to reach the branch with env_init() function call fail.
     */
    if (status != RL_SUCCESS) /* GCOVR_EXCL_BR_LINE */
    {
        /*
         * $Line Coverage Justification$
         * Line never reached, not able to force the application to reach this line.
         */
#if !(defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1))
        env_free_memory(rpmsg_lite_dev); /* GCOVR_EXCL_LINE */
#endif
        return RL_NULL; /* GCOVR_EXCL_LINE */
    }

    rpmsg_lite_dev->link_id = link_id;

    vq_names[0]            = "tx_vq"; /* swapped in case of remote */
    vq_names[1]            = "rx_vq";
    callback[0]            = rpmsg_lite_tx_callback;
    callback[1]            = rpmsg_lite_rx_callback;
    rpmsg_lite_dev->vq_ops = &remote_vq_ops;
#if defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1)
    rpmsg_lite_dev->sh_mem_base =
        (char *)RL_WORD_ALIGN_UP((uintptr_t)(char *)shmem_addr + 2U * shmem_config.vring_size);
#else
    rpmsg_lite_dev->sh_mem_base = (char *)RL_WORD_ALIGN_UP((uintptr_t)(char *)shmem_addr + (uint32_t)RL_VRING_OVERHEAD);
#endif /* defined(RL_ALLOW_CUSTOM_VRING_CONFIG) && (RL_ALLOW_CUSTOM_VRING_CONFIG == 1) */

    /* Create virtqueue for each vring. */
    for (idx = 0U; idx < 2U; idx++)
    {
#if defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1)
        ring_info.phy_addr  = (void *)(char *)((uintptr_t)(char *)RL_WORD_ALIGN_UP((uintptr_t)(char *)shmem_addr) +
                                              (uint32_t)((idx == 0U) ? (0U) : (shmem_config.vring_size)));
        ring_info.align     = shmem_config.vring_align;
        ring_info.num_descs = shmem_config.buffer_count;
#else
        ring_info.phy_addr  = (void *)(char *)((uintptr_t)(char *)RL_WORD_ALIGN_UP((uintptr_t)(char *)shmem_addr) +
                                              (uint32_t)((idx == 0U) ? (0U) : (VRING_SIZE)));
        ring_info.align     = VRING_ALIGN;
        ring_info.num_descs = RL_BUFFER_COUNT;
#endif /* defined(RL_ALLOW_CUSTOM_VRING_CONFIG) && (RL_ALLOW_CUSTOM_VRING_CONFIG == 1) */

#if defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1)
        status = virtqueue_create_static((uint16_t)(RL_GET_VQ_ID(link_id, idx)), vq_names[idx], &ring_info,
                                         callback[idx], virtqueue_notify, &vqs[idx],
                                         (struct vq_static_context *)&rpmsg_lite_dev->vq_ctxt[idx]);
#else
        status = virtqueue_create((uint16_t)(RL_GET_VQ_ID(link_id, idx)), vq_names[idx], &ring_info, callback[idx],
                                  virtqueue_notify, &vqs[idx]);
#endif /* RL_USE_STATIC_API */

        if (status != RL_SUCCESS)
        {
#if !(defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1))
            /* Free all already allocated memory for virtqueues */
            for (uint32_t a = 0U; a < 2U; a++)
            {
                if (RL_NULL != vqs[a])
                {
                    virtqueue_free(vqs[a]);
                }
            }
            env_free_memory(rpmsg_lite_dev);
#endif
            return RL_NULL;
        }

        /* virtqueue has reference to the RPMsg Lite instance */
        vqs[idx]->priv = (void *)rpmsg_lite_dev;
#if defined(RL_USE_ENVIRONMENT_CONTEXT) && (RL_USE_ENVIRONMENT_CONTEXT == 1)
        vqs[idx]->env = rpmsg_lite_dev->env;
#endif
#if defined(RL_VALIDATE_REMOTE_BUFFER_WINDOW) && (RL_VALIDATE_REMOTE_BUFFER_WINDOW == 1)
        /* Only the 2 * buffer_count buffers of the shared memory pool are valid descriptor targets */
#if defined(RL_ALLOW_CUSTOM_SHMEM_CONFIG) && (RL_ALLOW_CUSTOM_SHMEM_CONFIG == 1)
        virtqueue_set_buffer_window(vqs[idx], rpmsg_lite_dev->sh_mem_base,
                                    (uint32_t)RL_WORD_ALIGN_UP(shmem_config.buffer_payload_size + 16UL),
                                    2U * (uint32_t)shmem_config.buffer_count);
#else
        virtqueue_set_buffer_window(vqs[idx], rpmsg_lite_dev->sh_mem_base, (uint32_t)RL_BUFFER_SIZE,
                                    2U * (uint32_t)RL_BUFFER_COUNT);
#endif
#endif /* RL_VALIDATE_REMOTE_BUFFER_WINDOW */
    }

#if defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1)
    status = env_create_mutex((LOCK *)&rpmsg_lite_dev->lock, 1, &rpmsg_lite_dev->lock_static_ctxt);
#else
    status = env_create_mutex((LOCK *)&rpmsg_lite_dev->lock, 1);
#endif
    if (status != RL_SUCCESS)
    {
#if !(defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1))
        /* Free all already allocated memory for virtqueues */
        for (uint32_t b = 0U; b < 2U; b++)
        {
            virtqueue_free(vqs[b]);
        }
        env_free_memory(rpmsg_lite_dev);
#endif
        return RL_NULL;
    }

    // FIXME - a better way to handle this , tx for master is rx for remote and vice versa.
    rpmsg_lite_dev->tvq = vqs[0];
    rpmsg_lite_dev->rvq = vqs[1];

    /* Install ISRs */
#if defined(RL_USE_ENVIRONMENT_CONTEXT) && (RL_USE_ENVIRONMENT_CONTEXT == 1)
    rpmsg_lite_dev->link_state = 0;
    env_init_interrupt(rpmsg_lite_dev->env, rpmsg_lite_dev->tvq->vq_queue_index, rpmsg_lite_dev->tvq);
    env_init_interrupt(rpmsg_lite_dev->env, rpmsg_lite_dev->rvq->vq_queue_index, rpmsg_lite_dev->rvq);
    env_disable_interrupt(rpmsg_lite_dev->env, rpmsg_lite_dev->rvq->vq_queue_index);
    env_disable_interrupt(rpmsg_lite_dev->env, rpmsg_lite_dev->tvq->vq_queue_index);
    env_enable_interrupt(rpmsg_lite_dev->env, rpmsg_lite_dev->rvq->vq_queue_index);
    env_enable_interrupt(rpmsg_lite_dev->env, rpmsg_lite_dev->tvq->vq_queue_index);
#else
    rpmsg_lite_dev->link_state = 0;
    (void)platform_init_interrupt(rpmsg_lite_dev->tvq->vq_queue_index, rpmsg_lite_dev->tvq);
    (void)platform_init_interrupt(rpmsg_lite_dev->rvq->vq_queue_index, rpmsg_lite_dev->rvq);
    env_disable_interrupt(rpmsg_lite_dev->rvq->vq_queue_index);
    env_disable_interrupt(rpmsg_lite_dev->tvq->vq_queue_index);
    env_enable_interrupt(rpmsg_lite_dev->rvq->vq_queue_index);
    env_enable_interrupt(rpmsg_lite_dev->tvq->vq_queue_index);
#endif

    return rpmsg_lite_dev;
}

/*******************************************

 mmmm   mmmmmm mmmmm  mm   m mmmmm mmmmmmm
 #   "m #        #    #"m  #   #      #
 #    # #mmmmm   #    # #m #   #      #
 #    # #        #    #  # #   #      #
 #mmm"  #mmmmm mm#mm  #   ## mm#mm    #

********************************************/

int32_t rpmsg_lite_deinit(struct rpmsg_lite_instance *rpmsg_lite_dev)
{
    if (rpmsg_lite_dev == RL_NULL)
    {
        return RL_ERR_PARAM;
    }

    if (!((rpmsg_lite_dev->rvq != RL_NULL) && (rpmsg_lite_dev->tvq != RL_NULL) && (rpmsg_lite_dev->lock != RL_NULL)))
    {
        /* ERROR - trying to initialize uninitialized RPMSG? */
        RL_ASSERT((rpmsg_lite_dev->rvq != RL_NULL) && (rpmsg_lite_dev->tvq != RL_NULL) && \
                  (rpmsg_lite_dev->lock != RL_NULL));
        return RL_ERR_PARAM;
    }
#if defined(RL_USE_ENVIRONMENT_CONTEXT) && (RL_USE_ENVIRONMENT_CONTEXT == 1)
    env_deinit_interrupt(rpmsg_lite_dev->env, rpmsg_lite_dev->rvq->vq_queue_index);
    env_deinit_interrupt(rpmsg_lite_dev->env, rpmsg_lite_dev->tvq->vq_queue_index);
#else
    (void)platform_deinit_interrupt(rpmsg_lite_dev->rvq->vq_queue_index);
    (void)platform_deinit_interrupt(rpmsg_lite_dev->tvq->vq_queue_index);
#endif
    rpmsg_lite_dev->link_state = 0;

#if defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1)
    virtqueue_free_static(rpmsg_lite_dev->rvq);
    virtqueue_free_static(rpmsg_lite_dev->tvq);
#else
    virtqueue_free(rpmsg_lite_dev->rvq);
    virtqueue_free(rpmsg_lite_dev->tvq);
#endif /* RL_USE_STATIC_API */
    rpmsg_lite_dev->rvq = RL_NULL;
    rpmsg_lite_dev->tvq = RL_NULL;

    env_delete_mutex(rpmsg_lite_dev->lock);
#if defined(RL_USE_ENVIRONMENT_CONTEXT) && (RL_USE_ENVIRONMENT_CONTEXT == 1)
    (void)env_deinit(rpmsg_lite_dev->env);
#else
    (void)env_deinit();
#endif

#if !(defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1))
    env_free_memory(rpmsg_lite_dev);
#endif /* RL_USE_STATIC_API */

    return RL_SUCCESS;
}
