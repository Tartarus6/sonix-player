insmod leds_sgm31324_add.ko
# Two brightness banks of the same 16 patterns (Sonix: Settings > Power >
# LED brightness). Pattern N of bank b is N + 16*b; led.c adds the offset.
# Each line is registers 0-9 of the SGM31324. Only Reg6/7/8 (red, green, blue
# current, I = (code+1) * 0.125 mA) differ: bank 1 is 35% of stock, never below
# the chip's 0.125 mA. A dimmer bank was tried and dropped: the weak colours
# (both aquas, Wi-Fi) are already at that floor here, so it was barely darker
# and shifted their hue. Pattern 11 is the white LED on PF11 in bank 0
# (wled_pattern_id); it has no current control, so bank 1 mixes white from the
# RGB LED instead. Firmware with only bank 0 makes led.c fall back to it: the
# driver refuses a pattern number past its table.
cd /sys/module/leds_sgm31324_add/parameters/
echo i2c_bus_num=0 > sgm31324
echo enable_gpio=-1 > sgm31324
echo enable_active_level=-1 > sgm31324
echo wled_gpio=PF11 > sgm31324
echo wled_active_level=1 > sgm31324
echo wled_pattern_id=11 > sgm31324
echo alloc=32 > sgm31324
# bank 0: high (stock)
echo regs="00000000540001010706"  > sgm31324  #  1 idle aqua
echo regs="000000004500380B0000"  > sgm31324  #  2 PCM <=48k yellow
echo regs="00000000540000060600"  > sgm31324  #  3 PCM <=192k aqua
echo regs="00000000450040040000"  > sgm31324  #  4 PCM >192k orange
echo regs="00000000000000000006"  > sgm31324  #  5 off
echo regs="001E7D0042BB2F000006"  > sgm31324  #  6 charging red (breathing)
echo regs="000E7D0042663F000006"  > sgm31324  #  7 red (breathing, fast)
echo regs="00000000440000050006"  > sgm31324  #  8 MQA green
echo regs="00000000540000000D06"  > sgm31324  #  9 MQA Studio blue
echo regs="0000000051001C000506"  > sgm31324  # 10 MQA rendering magenta
echo regs="00000000000000000006"  > sgm31324  # 11 DSD white
echo regs="000E7D00686601010706"  > sgm31324  # 12 Wi-Fi transfer
echo regs="00000000510012000706"  > sgm31324  # 13 podcast purple
echo regs="00000000500000001F06"  > sgm31324  # 14 Bluetooth receiver blue
echo regs="00000000000000000006"  > sgm31324  # 15 spare (off)
echo regs="00000000000000000006"  > sgm31324  # 16 spare (off)
# bank 1: low (35%)
echo regs="00000000540000000206"  > sgm31324  # 17 idle aqua
echo regs="00000000450013030000"  > sgm31324  # 18 PCM <=48k yellow
echo regs="00000000540000010100"  > sgm31324  # 19 PCM <=192k aqua
echo regs="00000000450016010000"  > sgm31324  # 20 PCM >192k orange
echo regs="00000000000000000006"  > sgm31324  # 21 off
echo regs="001E7D0042BB10000006"  > sgm31324  # 22 charging red (breathing)
echo regs="000E7D00426615000006"  > sgm31324  # 23 red (breathing, fast)
echo regs="00000000440000010006"  > sgm31324  # 24 MQA green
echo regs="00000000540000000406"  > sgm31324  # 25 MQA Studio blue
echo regs="00000000510009000106"  > sgm31324  # 26 MQA rendering magenta
echo regs="00000000550009010706"  > sgm31324  # 27 DSD white
echo regs="000E7D00686600000206"  > sgm31324  # 28 Wi-Fi transfer
echo regs="00000000510006000206"  > sgm31324  # 29 podcast purple
echo regs="00000000500000000A06"  > sgm31324  # 30 Bluetooth receiver blue
echo regs="00000000000000000006"  > sgm31324  # 31 spare (off)
echo regs="00000000000000000006"  > sgm31324  # 32 spare (off)
echo register > sgm31324
