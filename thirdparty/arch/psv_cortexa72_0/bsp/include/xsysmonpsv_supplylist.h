#ifndef XSYSMONPSV_SUPPLYLIST
#define XSYSMONPSV_SUPPLYLIST

/*
 * The supply configuration table for sysmon
 */
typedef enum {
    VCCAUX,
    VCCINT,
    VCC_RAM,
    VCC_SOC,
    VCCAUX_PMC,
    VCC_PMC,
    VCC_PSFP,
    VCC_PSLP,
    VP_VN,
    EndList,
} XSysMonPsv_Supply;

#endif