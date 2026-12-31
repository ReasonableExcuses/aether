#ifndef AETHER_TEMPORAL_H
#define AETHER_TEMPORAL_H

namespace aether {

class Realm;

/**
 * @brief Initializes the ES2025 Temporal namespace and all built-in types:
 *        Temporal.Now, Temporal.PlainTime, Temporal.PlainDate,
 *        Temporal.PlainDateTime, Temporal.PlainYearMonth,
 *        Temporal.PlainMonthDay, Temporal.Duration, Temporal.Instant,
 *        and Temporal.ZonedDateTime.
 */
void InitializeTemporal(Realm& realm);

} // namespace aether

#endif // AETHER_TEMPORAL_H
