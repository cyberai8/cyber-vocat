#ifndef TIMEZONE_MANAGER_H_
#define TIMEZONE_MANAGER_H_

namespace TimezoneManager {

void ApplySavedTimezone();
void UpdateFromServer(const char* timezone, bool has_offset, int offset_minutes);

}  // namespace TimezoneManager

#endif  // TIMEZONE_MANAGER_H_
