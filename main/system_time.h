#ifndef SYSTEM_TIME_H_
#define SYSTEM_TIME_H_

class SystemTime {
public:
    /** Apply saved/default timezone at startup. */
    static void InitTimezone();

    /** Start SNTP after network is up (idempotent). */
    static void StartSync();

    /** True when RTC has been set to a plausible calendar year. */
    static bool IsSynced();
};

#endif  // SYSTEM_TIME_H_
