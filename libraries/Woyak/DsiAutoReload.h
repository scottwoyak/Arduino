#pragma once

#include <cstddef>
#include <cstdint>

#include <sdkconfig.h>
#include <soc/soc_caps.h>

#if defined(SOC_MIPI_DSI_SUPPORTED) && SOC_MIPI_DSI_SUPPORTED && !defined(CONFIG_LCD_DSI_ISR_CACHE_SAFE)

#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <hal/cache_ll.h>
#include <hal/dw_gdma_ll.h>

#include "Util.h"

#endif

///
/// <summary>
/// Scoped guard that keeps an ESP32-P4 MIPI-DSI display refreshing continuously through
/// SPI flash writes and erases (such as the OTA install phase), and restores the driver's
/// stock linked-list DMA mode when disabled or destroyed.
/// </summary>
/// <remarks>
/// ESP-IDF's DPI panel driver sends each frame as a single DW-GDMA linked-list block and
/// relies on the end-of-frame interrupt to start the next frame. Because arduino-esp32's
/// prebuilt ESP32-P4 libraries are compiled without CONFIG_LCD_DSI_ISR_CACHE_SAFE, that
/// interrupt cannot run while flash writes/erases have the cache disabled, starving the
/// DSI bridge and causing visible black/blue flashes on every flash erase.
///
/// Switching the active DSI DW-GDMA channel to hardware auto-reload mode lets DW-GDMA
/// re-stream the single PSRAM framebuffer indefinitely with no CPU interrupt required.
/// Only valid for single-framebuffer (num_fbs == 1) direct-draw setups that do not rely
/// on per-frame DPI driver callbacks (on_color_trans_done / on_refresh_done / on_vsync).
/// Automatically becomes a no-op if a future core enables CONFIG_LCD_DSI_ISR_CACHE_SAFE.
/// </remarks>
///
class DsiAutoReload
{
private:
#if defined(SOC_MIPI_DSI_SUPPORTED) && SOC_MIPI_DSI_SUPPORTED && !defined(CONFIG_LCD_DSI_ISR_CACHE_SAFE)
   static constexpr int64_t FRAME_WAIT_TIMEOUT_MICROS = 100000;
   static constexpr int64_t HALT_WAIT_TIMEOUT_MICROS = 50000;
   static constexpr uint32_t VERIFY_SETTLE_MICROS = 50000;
   static constexpr uint32_t VERIFY_SAMPLE_MICROS = 3000;

   bool _active = false;
   int8_t _channel = -1;
   uint32_t _base = 0;
   uint32_t _savedIntSig = 0;
   uint32_t _savedBlockTs = 0;
   uint32_t _savedCtl0 = 0;
   uint32_t _savedCtl1 = 0;

   static portMUX_TYPE& _lock()
   {
      static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
      return lock;
   }

   static int8_t _findDsiChannel()
   {
      for (int8_t i = 0; i < DW_GDMA_LL_CHANNELS_PER_GROUP; i++)
      {
         if ((DW_GDMA.chen0.val & (1u << i)) == 0)
         {
            continue;
         }
         if (DW_GDMA.ch[i].dar0.dar0 != MIPI_DSI_BRG_MEM_BASE)
         {
            continue;
         }
         return i;
      }
      return -1;
   }

   static void _restoreLinkedList(
      int8_t ch,
      uint32_t base,
      uint32_t savedIntSig,
      uint32_t savedBlockTs,
      uint32_t savedCtl0,
      uint32_t savedCtl1)
   {
      // Submit one linked-list item matching the driver's original setup and restore its
      // interrupt mask so the driver's end-of-frame ISR resumes normal operation.
      alignas(DW_GDMA_LL_LINK_LIST_ALIGNMENT) static dw_gdma_link_list_item_t restoreLli;
      dw_gdma_link_list_item_t* lli = reinterpret_cast<dw_gdma_link_list_item_t*>(
         CACHE_LL_L2MEM_NON_CACHE_ADDR(&restoreLli));
      volatile dmac_channel_reg_t* channel = &DW_GDMA.ch[ch];

      portENTER_CRITICAL(&_lock());
      dw_gdma_ll_channel_enable(&DW_GDMA, ch, false);
      int64_t haltStartMicros = esp_timer_get_time();
      while ((DW_GDMA.chen0.val & (1u << ch)) != 0)
      {
         if (esp_timer_get_time() - haltStartMicros > HALT_WAIT_TIMEOUT_MICROS)
         {
            dw_gdma_ll_channel_abort(&DW_GDMA, ch);
            break;
         }
      }
      dw_gdma_ll_channel_clear_intr(&DW_GDMA, ch, UINT32_MAX);

      lli->sar_lo.val = base;
      lli->sar_hi.val = 0;
      lli->dar_lo.val = MIPI_DSI_BRG_MEM_BASE;
      lli->dar_hi.val = 0;
      lli->block_ts_lo.val = savedBlockTs;
      lli->llp_lo.val = 0;
      lli->llp_hi.val = 0;
      lli->ctrl_lo.val = savedCtl0;
      lli->ctrl_hi.val = savedCtl1;
      dw_gdma_ll_lli_set_block_markers(lli, false, true, true);

      dw_gdma_ll_channel_set_src_multi_block_type(&DW_GDMA, ch, DW_GDMA_BLOCK_TRANSFER_LIST);
      dw_gdma_ll_channel_set_dst_multi_block_type(&DW_GDMA, ch, DW_GDMA_BLOCK_TRANSFER_LIST);
      dw_gdma_ll_channel_set_link_list_master_port(&DW_GDMA, ch, DW_GDMA_LL_MASTER_PORT_MEMORY);
      dw_gdma_ll_channel_set_link_list_head_addr(
         &DW_GDMA,
         ch,
         static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&restoreLli)));
      channel->int_sig_ena0.val = savedIntSig;
      __sync_synchronize();
      dw_gdma_ll_channel_enable(&DW_GDMA, ch, true);
      portEXIT_CRITICAL(&_lock());
   }
#endif

public:
   ///
   /// <summary>
   /// Constructs an inactive DsiAutoReload guard.
   /// </summary>
   ///
   DsiAutoReload() = default;

   DsiAutoReload(const DsiAutoReload&) = delete;
   DsiAutoReload& operator=(const DsiAutoReload&) = delete;

   ///
   /// <summary>
   /// Restores the DPI driver's linked-list DMA mode if auto-reload is still active.
   /// </summary>
   ///
   ~DsiAutoReload()
   {
      disable();
   }

   ///
   /// <summary>
   /// Switches the running MIPI-DSI DW-GDMA channel into hardware auto-reload mode so the
   /// given single framebuffer repeats without CPU interrupts.
   /// </summary>
   /// <param name="fb">Pointer to the panel's PSRAM framebuffer.</param>
   /// <param name="fbBytes">Total size of the framebuffer in bytes.</param>
   /// <returns>
   /// 0 on success (or when no workaround is needed); a negative error code if the DMA
   /// channel could not be switched and was left in or restored to the driver's default mode.
   /// </returns>
   ///
   int8_t enable(const void* fb, size_t fbBytes)
   {
#if defined(SOC_MIPI_DSI_SUPPORTED) && SOC_MIPI_DSI_SUPPORTED && !defined(CONFIG_LCD_DSI_ISR_CACHE_SAFE)
      ASSERT(fb != nullptr);
      ASSERT(fbBytes > 0);

      if (_active)
      {
         return 0;
      }

      int8_t ch = _findDsiChannel();
      if (ch < 0)
      {
         return -1;
      }

      volatile dmac_channel_reg_t* channel = &DW_GDMA.ch[ch];
      if (channel->cfg0.src_multblk_type != DW_GDMA_BLOCK_TRANSFER_LIST ||
          channel->cfg0.dst_multblk_type != DW_GDMA_BLOCK_TRANSFER_LIST)
      {
         return -2;
      }

      const size_t beatBytes = static_cast<size_t>(1u) << channel->ctl0.src_tr_width;
      if ((static_cast<size_t>(channel->block_ts0.block_ts) + 1) * beatBytes != fbBytes)
      {
         return -3;
      }

      const uint32_t base = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(fb));
      const uint32_t savedIntSig = channel->int_sig_ena0.val;
      const uint32_t savedBlockTs = channel->block_ts0.val;
      const uint32_t savedCtl0 = channel->ctl0.val;
      const uint32_t savedCtl1 = channel->ctl1.val;

      int64_t waitStartMicros = esp_timer_get_time();
      int8_t result = 0;

      portENTER_CRITICAL(&_lock());

      // 1. Wait until the current frame is 20%..67% transferred so the previous
      //    end-of-frame ISR has finished and the next frame boundary is milliseconds away.
      for (;;)
      {
         uint32_t offset = channel->sar0.sar0 - base;
         if (offset >= fbBytes / 5 && offset <= (fbBytes * 2) / 3)
         {
            break;
         }
         if (esp_timer_get_time() - waitStartMicros > FRAME_WAIT_TIMEOUT_MICROS)
         {
            result = -4;
            break;
         }
      }

      // 2. Mask channel interrupts to the CPU so the driver's end-of-frame ISR does not
      //    restart the linked list, allowing the channel to halt cleanly at frame end.
      if (result == 0)
      {
         dw_gdma_ll_channel_enable_intr_propagation(&DW_GDMA, ch, UINT32_MAX, false);
         int64_t haltStartMicros = esp_timer_get_time();
         while ((DW_GDMA.chen0.val & (1u << ch)) != 0)
         {
            if (esp_timer_get_time() - haltStartMicros > HALT_WAIT_TIMEOUT_MICROS)
            {
               result = -5;
               break;
            }
         }
      }

      // 3. During vertical blanking, reconfigure the channel to auto-reload the same
      //    framebuffer indefinitely in hardware and re-enable it.
      if (result == 0)
      {
         dw_gdma_ll_channel_clear_intr(&DW_GDMA, ch, UINT32_MAX);
         dw_gdma_ll_channel_set_src_multi_block_type(&DW_GDMA, ch, DW_GDMA_BLOCK_TRANSFER_RELOAD);
         dw_gdma_ll_channel_set_dst_multi_block_type(&DW_GDMA, ch, DW_GDMA_BLOCK_TRANSFER_RELOAD);
         dw_gdma_ll_channel_set_src_addr(&DW_GDMA, ch, base);
         dw_gdma_ll_channel_set_dst_addr(&DW_GDMA, ch, MIPI_DSI_BRG_MEM_BASE);
         channel->block_ts0.val = savedBlockTs;
         dw_gdma_ll_channel_set_block_markers(&DW_GDMA, ch, false, false, false);
         dw_gdma_ll_channel_enable(&DW_GDMA, ch, true);
      }
      else if (result == -5)
      {
         channel->int_sig_ena0.val = savedIntSig;
      }

      portEXIT_CRITICAL(&_lock());

      if (result != 0)
      {
         return result;
      }

      // 4. Verify the channel is still enabled and advancing after ~3 frames.
      esp_rom_delay_us(VERIFY_SETTLE_MICROS);
      uint32_t addrA = channel->sar0.sar0;
      esp_rom_delay_us(VERIFY_SAMPLE_MICROS);
      uint32_t addrB = channel->sar0.sar0;
      if ((DW_GDMA.chen0.val & (1u << ch)) != 0 && addrA != addrB)
      {
         _channel = ch;
         _base = base;
         _savedIntSig = savedIntSig;
         _savedBlockTs = savedBlockTs;
         _savedCtl0 = savedCtl0;
         _savedCtl1 = savedCtl1;
         _active = true;
         return 0;
      }

      _restoreLinkedList(ch, base, savedIntSig, savedBlockTs, savedCtl0, savedCtl1);
      return -6;
#else
      (void)fb;
      (void)fbBytes;
      return 0;
#endif
   }

   ///
   /// <summary>
   /// Restores the DPI driver's original linked-list DMA mode if auto-reload is currently
   /// active; no-op otherwise.
   /// </summary>
   ///
   void disable()
   {
#if defined(SOC_MIPI_DSI_SUPPORTED) && SOC_MIPI_DSI_SUPPORTED && !defined(CONFIG_LCD_DSI_ISR_CACHE_SAFE)
      if (!_active)
      {
         return;
      }

      _restoreLinkedList(_channel, _base, _savedIntSig, _savedBlockTs, _savedCtl0, _savedCtl1);
      _active = false;
      _channel = -1;
#endif
   }

   ///
   /// <summary>
   /// Returns whether this guard currently holds the MIPI-DSI DMA channel in auto-reload mode.
   /// </summary>
   /// <returns>True if auto-reload is active; otherwise false.</returns>
   ///
   bool isActive() const
   {
#if defined(SOC_MIPI_DSI_SUPPORTED) && SOC_MIPI_DSI_SUPPORTED && !defined(CONFIG_LCD_DSI_ISR_CACHE_SAFE)
      return _active;
#else
      return false;
#endif
   }
};
