  FILE FREEFORM = A1E235DE-E825-4591-9623-C43175811826 {
    SECTION UI = "SecParti.cfg"
    SECTION RAW = Binaries/baldur/RawFiles/SecParti.cfg
  }

  FILE FREEFORM = 21E9BDD9-6C3F-4F10-84A5-BBEC322741F1 {
    SECTION UI = "uefipil.cfg"
    SECTION RAW = Binaries/baldur/RawFiles/uefipil.cfg
  }

!if $(USE_CUSTOM_DISPLAY_DRIVER) == 1
  FILE FREEFORM = 0B198152-8228-4E1B-BCEB-B4480864F42A {
    SECTION UI = "Panel_baldur_nt36523_csot_3k_dsc_video_panel.xml"
    SECTION RAW = Binaries/baldur/RawFiles/Panel_baldur_nt36523_csot_3k_dsc_video_panel.xml
  }

  FILE FREEFORM = 03E9256F-E621-48D8-8576-7E3B4FCF2D41 {
    SECTION UI = "PanelSimConfig.csv"
    SECTION RAW = Binaries/baldur/RawFiles/PanelSimConfig.csv
  }
!endif
