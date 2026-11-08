/*
 * This file registers the FreeType modules compiled into the library.
 *
 * PrismLab change (the only one in this copy of FreeType 2.14.3): the stock list names every driver; this copy builds only what
 * glyph outline loading needs, so the list is cut to the TrueType and CFF (OpenType) drivers and their helper modules.
 * Built sources: src/base (ftbase, ftbbox, ftdebug, ftglyph, ftinit, ftsystem), truetype, sfnt, psnames, cff, psaux, pshinter.
 * No renderers are registered: the engine never rasterises with FreeType, msdfgen does the distance fields.
 */

FT_USE_MODULE( FT_Driver_ClassRec, tt_driver_class )
FT_USE_MODULE( FT_Driver_ClassRec, cff_driver_class )
FT_USE_MODULE( FT_Module_Class, psaux_module_class )
FT_USE_MODULE( FT_Module_Class, psnames_module_class )
FT_USE_MODULE( FT_Module_Class, pshinter_module_class )
FT_USE_MODULE( FT_Module_Class, sfnt_module_class )

/* EOF */
