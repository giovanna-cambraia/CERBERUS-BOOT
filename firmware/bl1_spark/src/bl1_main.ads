procedure BL1_Main
with
  No_Return,
  SPARK_Mode => Off;

pragma Export (C, BL1_Main, "bl1_main");