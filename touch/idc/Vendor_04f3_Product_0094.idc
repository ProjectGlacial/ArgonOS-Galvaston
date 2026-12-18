# Elan I2C touchpad 04f3:0094 (driver elan_i2c, Module ID 0x0094), as in the Dell Chromebook 11 3189 (#396).
# Same family as 04f3:009a (#86): a light tap reads under libgestures' default Tap Minimum Pressure of 25,
# so tap to click never fired. Same values as 04f3:009a, which the reporter of #86 tested.
gestureProp.Pressure_Calibration_Slope = 3.0
gestureProp.Pressure_Calibration_Offset = 5.0
gestureProp.Tap_Minimum_Pressure = 15.0
gestureProp.Integrated_Touchpad = 1
