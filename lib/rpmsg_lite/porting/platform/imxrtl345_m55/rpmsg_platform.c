/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */
#include <stdio.h>
#include <string.h>

#include "rpmsg_platform.h"
#include "rpmsg_env.h"

#include "fsl_device_registers.h"
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES))
#include "fsl_event_ctrl.h"
#elif (defined(IMXRTL3459AAA_cm55_core1_SERIES))
#include "fsl_nss_event.h"
#endif
#if defined(RL_USE_MCMGR_IPC_ISR_HANDLER) && (RL_USE_MCMGR_IPC_ISR_HANDLER == 1)
#include "mcmgr.h"
#endif

#if defined(RL_USE_ENVIRONMENT_CONTEXT) && (RL_USE_ENVIRONMENT_CONTEXT == 1)
#error "This RPMsg-Lite port requires RL_USE_ENVIRONMENT_CONTEXT set to 0"
#endif

static int32_t isr_counter0 = 0; /* RL_PLATFORM_IMXRTL345_M55_0_M55_1_LINK_ID isr counter */
static int32_t isr_counter1 = 0; /* RL_PLATFORM_IMXRTL345_M55_0_HIFI5_LINK_ID isr counter */
static int32_t isr_counter2 = 0; /* RL_PLATFORM_IMXRTL345_M55_1_HIFI5_LINK_ID isr counter */
static int32_t isr_counter3 = 0; /* RL_PLATFORM_IMXRTL345_M55_0_CFDSP3_0_LINK_ID isr counter */
static int32_t isr_counter4 = 0; /* RL_PLATFORM_IMXRTL345_M55_0_CFDSP3_1_LINK_ID isr counter */

static int32_t disable_counter0 = 0;
static int32_t disable_counter1 = 0;
static int32_t disable_counter2 = 0;
static int32_t disable_counter3 = 0;
static int32_t disable_counter4 = 0;
static void *platform_lock;
#if defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1)
static LOCK_STATIC_CONTEXT platform_lock_static_ctxt;
#endif

#if defined(RL_USE_MCMGR_IPC_ISR_HANDLER) && (RL_USE_MCMGR_IPC_ISR_HANDLER == 1)
static void mcmgr_event_handler(mcmgr_core_t coreNum, uint16_t vring_idx, void *context)
{
    /* Unused */
    (void)context;
    (void)coreNum;

    env_isr((uint32_t)vring_idx);
}

#else
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES))
void NSS_CM_EVENT0_DriverIRQHandler(void)
{
    EVENT_CTRL_ClearInterruptStatus(CTRLSS__EVENT_CTRL_0, kEVENT_CTRL_INT_NSS_CM_SYNC0);
    CTRLSS__EVENT_CTRL_0->EVENT_STATUS0 = kEVENT_CTRL_INT_NSS_CM_SYNC0;
    env_isr(RL_PLATFORM_IMXRTL345_M55_0_M55_1_COM_ID << 3U);
    SDK_ISR_EXIT_BARRIER;
}
void NSS_CM_EVENT1_DriverIRQHandler(void)
{
    EVENT_CTRL_ClearInterruptStatus(CTRLSS__EVENT_CTRL_0, kEVENT_CTRL_INT_NSS_CM_SYNC1);
    CTRLSS__EVENT_CTRL_0->EVENT_STATUS0 = kEVENT_CTRL_INT_NSS_CM_SYNC1;
    env_isr((uint32_t)(0x01U | (RL_PLATFORM_IMXRTL345_M55_0_M55_1_COM_ID << 3U)));
    SDK_ISR_EXIT_BARRIER;
}
#elif (defined(IMXRTL3459AAA_cm55_core1_SERIES))
void NSS_EVENT0_IRQHandler(void)
{
    //RL_EVENTBUS_ClearIrq(0x1);
    NSS_EVENT_ClearInterruptStatus(NSS__EVENT_BUS, kNSS_EVENT_INT_PROG_IRQ0);
    //RL_EVENTBUS_ClearEventStatus0(0x1);
    NSS_EVENT_ClearEventStatus(NSS__EVENT_BUS, kNSS_EVENT_INT_PROG_IRQ0);
    env_isr(RL_PLATFORM_IMXRTL345_M55_0_M55_1_COM_ID << 3U);
}
void CSS_IRQHandler(void)
{
    //RL_EVENTBUS_ClearIrq(0x2);
    NSS_EVENT_ClearInterruptStatus(NSS__EVENT_BUS, kNSS_EVENT_INT_PROG_IRQ1);
    //RL_EVENTBUS_ClearEventStatus0(0x2);
    NSS_EVENT_ClearEventStatus(NSS__EVENT_BUS, kNSS_EVENT_INT_PROG_IRQ1);
    env_isr((uint32_t)(0x01U | (RL_PLATFORM_IMXRTL345_M55_0_M55_1_COM_ID << 3U)));
}
#endif
#endif /* defined(RL_USE_MCMGR_IPC_ISR_HANDLER) && (RL_USE_MCMGR_IPC_ISR_HANDLER == 1) */

static void platform_global_isr_disable(void)
{
    __asm volatile("cpsid i");
}

static void platform_global_isr_enable(void)
{
    __asm volatile("cpsie i");
}

int32_t platform_init_interrupt(uint32_t vector_id, void *isr_data)
{
    if (platform_lock != ((void *)0))
    {
        /* Register ISR to environment layer */
        env_register_isr(vector_id, isr_data);

        /* Prepare the MU Hardware, enable channel 1 interrupt */
        env_lock_mutex(platform_lock);

        switch (RL_GET_COM_ID(vector_id))
        {
            case RL_PLATFORM_IMXRTL345_M55_0_M55_1_COM_ID:
                RL_ASSERT(0 <= isr_counter0);
                if (isr_counter0 < 2)
                {
#if !(defined(RL_USE_MCMGR_IPC_ISR_HANDLER) && (RL_USE_MCMGR_IPC_ISR_HANDLER == 1))
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES))
                    EVENT_CTRL_EnableInterrupts(CTRLSS__EVENT_CTRL_0, (1UL << (RL_GET_Q_ID(vector_id))));
#elif (defined(IMXRTL3459AAA_cm55_core1_SERIES))
                    NSS_EVENT_EnableInterrupts(NSS__EVENT_BUS, (1UL << (RL_GET_Q_ID(vector_id))));
#endif
#endif /* !(defined(RL_USE_MCMGR_IPC_ISR_HANDLER) && (RL_USE_MCMGR_IPC_ISR_HANDLER == 1)) */
                }
                isr_counter0++;
                break;
            case RL_PLATFORM_IMXRTL345_M55_0_HIFI5_COM_ID:
                RL_ASSERT(0 <= isr_counter1);
                if (isr_counter1 < 2)
                {
                }
                isr_counter1++;
                break;
            case RL_PLATFORM_IMXRTL345_M55_1_HIFI5_COM_ID:
                RL_ASSERT(0 <= isr_counter2);
                if (isr_counter2 < 2)
                {
                }
                isr_counter2++;
                break;
            case RL_PLATFORM_IMXRTL345_M55_0_CFDSP3_0_COM_ID:
                RL_ASSERT(0 <= isr_counter3);
                if (isr_counter3 < 2)
                {
                }
                isr_counter3++;
                break;
            case RL_PLATFORM_IMXRTL345_M55_0_CFDSP3_1_COM_ID:
                RL_ASSERT(0 <= isr_counter4);
                if (isr_counter4 < 2)
                {
                }
                isr_counter4++;
                break;
            default:
                /* All the cases have been listed above, the default clause should not be reached. */
                break;
        }

        env_unlock_mutex(platform_lock);
        return 0;
    }
    else
    {
        return -1;
    }
}

int32_t platform_deinit_interrupt(uint32_t vector_id)
{
    if (platform_lock != ((void *)0))
    {
        /* Prepare the MU Hardware */
        env_lock_mutex(platform_lock);

        switch (RL_GET_COM_ID(vector_id))
        {
            case RL_PLATFORM_IMXRTL345_M55_0_M55_1_COM_ID:
                RL_ASSERT(0 < isr_counter0);
                isr_counter0--;
                if (isr_counter0 < 2)
                {
#if !(defined(RL_USE_MCMGR_IPC_ISR_HANDLER) && (RL_USE_MCMGR_IPC_ISR_HANDLER == 1))
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES))
                    EVENT_CTRL_DisableInterrupts(CTRLSS__EVENT_CTRL_0, (1UL << (RL_GET_Q_ID(vector_id))));
#elif (defined(IMXRTL3459AAA_cm55_core1_SERIES))
                    NSS_EVENT_DisableInterrupts(NSS__EVENT_BUS, (1UL << (RL_GET_Q_ID(vector_id))));
#endif
#endif /* !(defined(RL_USE_MCMGR_IPC_ISR_HANDLER) && (RL_USE_MCMGR_IPC_ISR_HANDLER == 1)) */
                }
                break;
            case RL_PLATFORM_IMXRTL345_M55_0_HIFI5_COM_ID:
                RL_ASSERT(0 < isr_counter1);
                isr_counter1--;
                if (isr_counter1 < 2)
                {
                }
                break;
            case RL_PLATFORM_IMXRTL345_M55_1_HIFI5_COM_ID:
                RL_ASSERT(0 < isr_counter2);
                isr_counter2--;
                if (isr_counter2 < 2)
                {
                }
                break;
            case RL_PLATFORM_IMXRTL345_M55_0_CFDSP3_0_COM_ID:
                RL_ASSERT(0 < isr_counter3);
                isr_counter3--;
                if (isr_counter3 < 2)
                {
                }
                break;
            case RL_PLATFORM_IMXRTL345_M55_0_CFDSP3_1_COM_ID:
                RL_ASSERT(0 < isr_counter4);
                isr_counter4--;
                if (isr_counter4 < 2)
                {
                }
                break;
            default:
                /* All the cases have been listed above, the default clause should not be reached. */
                break;
        }

        /* Unregister ISR from environment layer */
        env_unregister_isr(vector_id);

        env_unlock_mutex(platform_lock);

        return 0;
    }
    else
    {
        return -1;
    }
}

void platform_notify(uint32_t vector_id)
{
    env_lock_mutex(platform_lock);
#if defined(RL_USE_MCMGR_IPC_ISR_HANDLER) && (RL_USE_MCMGR_IPC_ISR_HANDLER == 1)
    switch (RL_GET_COM_ID(vector_id))
    {
        case RL_PLATFORM_IMXRTL345_M55_0_M55_1_COM_ID:
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES))
            (void)MCMGR_TriggerEvent(kMCMGR_Core1, kMCMGR_RemoteRPMsgEvent, (uint16_t)(vector_id & 0xFFFFU));
#elif (defined(IMXRTL3459AAA_cm55_core1_SERIES))
            (void)MCMGR_TriggerEvent(kMCMGR_Core0, kMCMGR_RemoteRPMsgEvent, (uint16_t)(vector_id & 0xFFFFU));
#endif
            break;
        case RL_PLATFORM_IMXRTL345_M55_0_HIFI5_COM_ID:
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES))
            (void)MCMGR_TriggerEvent(kMCMGR_Core2, kMCMGR_RemoteRPMsgEvent, (uint16_t)(vector_id & 0xFFFFU));
#endif
            break;
        case RL_PLATFORM_IMXRTL345_M55_1_HIFI5_COM_ID:
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES_xxxNSSxxx))
            (void)MCMGR_TriggerEvent(kMCMGR_Core3, kMCMGR_RemoteRPMsgEvent, (uint16_t)(vector_id & 0xFFFFU));
#endif
            break;
        case RL_PLATFORM_IMXRTL345_M55_0_CFDSP3_0_COM_ID:
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES))
            (void)MCMGR_TriggerEvent(kMCMGR_Core3, kMCMGR_RemoteRPMsgEvent, (uint16_t)(vector_id & 0xFFFFU));
#endif
            break;
        case RL_PLATFORM_IMXRTL345_M55_0_CFDSP3_1_COM_ID:
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES_xxxNSSxxx))
            (void)MCMGR_TriggerEvent(kMCMGR_Core2, kMCMGR_RemoteRPMsgEvent, (uint16_t)(vector_id & 0xFFFFU));
#endif
            break;
        default:
            /* All the cases have been listed above, the default clause should not be reached. */
            break;
    }
#else
    switch (RL_GET_COM_ID(vector_id))
    {
        case RL_PLATFORM_IMXRTL345_M55_0_M55_1_COM_ID:
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES))
            (void)EVENT_CTRL_GenerateOutputEvent(CTRLSS__EVENT_CTRL_0, (1UL << (RL_GET_Q_ID(vector_id))));
#elif (defined(IMXRTL3459AAA_cm55_core1_SERIES))
            (void)NSS_EVENT_GenerateOutputEvent(NSS__EVENT_BUS, (1UL << (RL_GET_Q_ID(vector_id))));
#endif
            break;
        case RL_PLATFORM_IMXRTL345_M55_0_HIFI5_COM_ID:
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES))
            (void)EVENT_CTRL_GenerateOutputEvent(CTRLSS__EVENT_CTRL_0, (1UL << (RL_GET_Q_ID(vector_id))));
#endif
            break;
        case RL_PLATFORM_IMXRTL345_M55_1_HIFI5_COM_ID:
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES_xxxNSSxxx))
            (void)EVENT_CTRL_GenerateOutputEvent(CTRLSS__EVENT_CTRL_0, (1UL << (RL_GET_Q_ID(vector_id))));
#endif
            break;
        case RL_PLATFORM_IMXRTL345_M55_0_CFDSP3_0_COM_ID:
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES))
            (void)EVENT_CTRL_GenerateOutputEvent(CTRLSS__EVENT_CTRL_0, (1UL << (RL_GET_Q_ID(vector_id))));
#endif
            break;
        case RL_PLATFORM_IMXRTL345_M55_0_CFDSP3_1_COM_ID:
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES_xxxNSSxxx))
            (void)EVENT_CTRL_GenerateOutputEvent(CTRLSS__EVENT_CTRL_0, (1UL << (RL_GET_Q_ID(vector_id))));
#endif
            break;
        default:
            /* All the cases have been listed above, the default clause should not be reached. */
            break;
    }
#endif
    env_unlock_mutex(platform_lock);
}

/**
 * platform_time_delay
 *
 * @param num_msec Delay time in ms.
 *
 * This is not an accurate delay, it ensures at least num_msec passed when return.
 */
void platform_time_delay(uint32_t num_msec)
{
    uint32_t loop;

    /* Recalculate the CPU frequency */
    SystemCoreClockUpdate();

    /* Calculate the CPU loops to delay, each loop has 3 cycles */
    loop = SystemCoreClock / 3U / 1000U * num_msec;

    /* There's some difference among toolchains, 3 or 4 cycles each loop */
    while (loop > 0U)
    {
        __NOP();
        loop--;
    }
}

/**
 * platform_in_isr
 *
 * Return whether CPU is processing IRQ
 *
 * @return True for IRQ, false otherwise.
 *
 */
int32_t platform_in_isr(void)
{
    return (((SCB->ICSR & SCB_ICSR_VECTACTIVE_Msk) != 0UL) ? 1 : 0);
}

/**
 * platform_interrupt_enable
 *
 * Enable peripheral-related interrupt
 *
 * @param vector_id Virtual vector ID that needs to be converted to IRQ number
 *
 * @return vector_id Return value is never checked.
 *
 */
int32_t platform_interrupt_enable(uint32_t vector_id)
{
    platform_global_isr_disable();
    switch (RL_GET_COM_ID(vector_id))
    {
        case RL_PLATFORM_IMXRTL345_M55_0_M55_1_COM_ID:
            RL_ASSERT(0 < disable_counter0);
            disable_counter0--;
            if (disable_counter0 == 0)
            {
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES))
                NVIC_EnableIRQ(NSS_CM_EVENT0_IRQn);
#elif (defined(IMXRTL3459AAA_cm55_core1_SERIES))
                NVIC_EnableIRQ(NSS_EVENT0_IRQn);
                NVIC_EnableIRQ(NSS_EVENT1_IRQn);
#endif
            }
            break;
        case RL_PLATFORM_IMXRTL345_M55_0_HIFI5_COM_ID:
            RL_ASSERT(0 < disable_counter1);
            disable_counter1--;
            if (disable_counter1 == 0)
            {
            }
            break;
        case RL_PLATFORM_IMXRTL345_M55_1_HIFI5_COM_ID:
            RL_ASSERT(0 < disable_counter2);
            disable_counter2--;
            if (disable_counter2 == 0)
            {
            }
            break;
        case RL_PLATFORM_IMXRTL345_M55_0_CFDSP3_0_COM_ID:
            RL_ASSERT(0 < disable_counter3);
            disable_counter3--;
            if (disable_counter3 == 0)
            {
            }
            break;
        case RL_PLATFORM_IMXRTL345_M55_0_CFDSP3_1_COM_ID:
            RL_ASSERT(0 < disable_counter4);
            disable_counter4--;
            if (disable_counter4 == 0)
            {
            }
            break;
        default:
            /* All the cases have been listed above, the default clause should not be reached. */
            break;
    }
    platform_global_isr_enable();
    return 0;
}

/**
 * platform_interrupt_disable
 *
 * Disable peripheral-related interrupt.
 *
 * @param vector_id Virtual vector ID that needs to be converted to IRQ number
 *
 * @return vector_id Return value is never checked.
 *
 */
int32_t platform_interrupt_disable(uint32_t vector_id)
{
    platform_global_isr_disable();
    /* virtqueues use the same NVIC vector
       if counter is set - the interrupts are disabled */
    switch (RL_GET_COM_ID(vector_id))
    {
        case RL_PLATFORM_IMXRTL345_M55_0_M55_1_COM_ID:
            RL_ASSERT(0 <= disable_counter0);
            if (disable_counter0 == 0)
            {
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES))
                NVIC_DisableIRQ(NSS_CM_EVENT0_IRQn);
#elif (defined(IMXRTL3459AAA_cm55_core1_SERIES))
                NVIC_DisableIRQ(NSS_EVENT0_IRQn);
                NVIC_DisableIRQ(NSS_EVENT1_IRQn);
#endif
            }
            disable_counter0++;
            break;
        case RL_PLATFORM_IMXRTL345_M55_0_HIFI5_COM_ID:
            RL_ASSERT(0 <= disable_counter1);
            if (disable_counter1 == 0)
            {
            }
            disable_counter1++;
            break;
        case RL_PLATFORM_IMXRTL345_M55_1_HIFI5_COM_ID:
            RL_ASSERT(0 <= disable_counter2);
            if (disable_counter2 == 0)
            {
            }
            disable_counter2++;
            break;
        case RL_PLATFORM_IMXRTL345_M55_0_CFDSP3_0_COM_ID:
            RL_ASSERT(0 <= disable_counter3);
            if (disable_counter3 == 0)
            {
            }
            disable_counter3++;
            break;
        case RL_PLATFORM_IMXRTL345_M55_0_CFDSP3_1_COM_ID:
            RL_ASSERT(0 <= disable_counter4);
            if (disable_counter4 == 0)
            {
            }
            disable_counter4++;
            break;
        default:
            /* All the cases have been listed above, the default clause should not be reached. */
            break;
    }
    platform_global_isr_enable();
    return 0;
}

/**
 * platform_map_mem_region
 *
 * Dummy implementation
 *
 */
void platform_map_mem_region(uint32_t vrt_addr, uint32_t phy_addr, uint32_t size, uint32_t flags)
{
}

/**
 * platform_cache_all_flush_invalidate
 *
 * Dummy implementation
 *
 */
void platform_cache_all_flush_invalidate(void)
{
}

/**
 * platform_cache_disable
 *
 * Dummy implementation
 *
 */
void platform_cache_disable(void)
{
}

/**
 * platform_cache_flush
 *
 * Empty implementation
 *
 */
void platform_cache_flush(void *data, uint32_t len)
{
}

/**
 * platform_cache_invalidate
 *
 * Empty implementation
 *
 */
void platform_cache_invalidate(void *data, uint32_t len)
{
}

/**
 * platform_vatopa
 *
 * Dummy implementation
 *
 */
uintptr_t platform_vatopa(void *addr)
{
    return ((uintptr_t)(char *)addr);
}

/**
 * platform_patova
 *
 * Dummy implementation
 *
 */
void *platform_patova(uintptr_t addr)
{
    return ((void *)(char *)addr);
}

/**
 * platform_init
 *
 * platform/environment init
 */
int32_t platform_init(void)
{
#if defined(RL_USE_MCMGR_IPC_ISR_HANDLER) && (RL_USE_MCMGR_IPC_ISR_HANDLER == 1)
    mcmgr_status_t retval = kStatus_MCMGR_Error;
    retval                = MCMGR_RegisterEvent(kMCMGR_RemoteRPMsgEvent, mcmgr_event_handler, ((void *)0));

    if (kStatus_MCMGR_Success != retval)
    {
        return -1;
    }
#else
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES))
    NVIC_SetPriority(NSS_CM_EVENT0_IRQn, 5);
    /* Enable interrupts for events we'll receive from NSS */
    EVENT_CTRL_EnableInterrupts(CTRLSS__EVENT_CTRL_0, kEVENT_CTRL_INT_NSS_CM_SYNC0 | kEVENT_CTRL_INT_NSS_CM_SYNC1);
    NVIC_EnableIRQ(NSS_CM_EVENT0_IRQn);
#elif (defined(IMXRTL3459AAA_cm55_core1_SERIES))
    //RL_EVENTBUS_ProgramIrq(0, 0x18);
    NSS_EVENT_SetIrqSource(NSS__EVENT_BUS, 0U, kNSS_EVENT_LINE_CSS_SYNC0);
    //RL_EVENTBUS_ProgramIrq(1, 0x19);
    NSS_EVENT_SetIrqSource(NSS__EVENT_BUS, 0U, kNSS_EVENT_LINE_CSS_SYNC1);
    NVIC_SetPriority(NSS_EVENT0_IRQn, 2);
    NVIC_SetPriority(NSS_EVENT1_IRQn, 2);
    //RL_EVENTBUS_EnableIrq(0);
    NSS_EVENT_EnableInterrupts(NSS__EVENT_BUS, kNSS_EVENT_INT_PROG_IRQ0);
    //RL_EVENTBUS_EnableIrq(1);
    NSS_EVENT_EnableInterrupts(NSS__EVENT_BUS, kNSS_EVENT_INT_PROG_IRQ1);
    NVIC_EnableIRQ(NSS_EVENT0_IRQn); // NSS_VECTOR_TABLE_PROG_IRQ_OFFSET 35
    NVIC_EnableIRQ(NSS_EVENT1_IRQn); // NSS_VECTOR_TABLE_PROG_IRQ_OFFSET 36
#endif
#endif

    /* Create lock used in multi-instanced RPMsg */
#if defined(RL_USE_STATIC_API) && (RL_USE_STATIC_API == 1)
    if (0 != env_create_mutex(&platform_lock, 1, &platform_lock_static_ctxt))
#else
    if (0 != env_create_mutex(&platform_lock, 1))
#endif
    {
        return -1;
    }

    return 0;
}

/**
 * platform_deinit
 *
 * platform/environment deinit process
 */
int32_t platform_deinit(void)
{
#if (defined(IMXRTL3459AAA_cm55_core0_SERIES))
#elif (defined(IMXRTL3459AAA_cm55_core1_SERIES))
#endif

    /* Delete lock used in multi-instanced RPMsg */
    env_delete_mutex(platform_lock);
    platform_lock = ((void *)0);
    return 0;
}
