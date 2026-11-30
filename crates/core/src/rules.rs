//! Request rules: at most one open request, minimum interval after a manual
//! response, weekly limit.
//!
//! Both sides keep a [`Ledger`] per contact and direction and run the same
//! check. The person asked uses it on incoming requests with their own rules
//! and is the one that counts. The asking side uses it on its own sent
//! requests with the rules of the other side, only to lock the button and
//! show when the next request is possible.
//!
//! All times are Unix seconds. The time of a request is its sending time, so
//! that both sides count the same moment even when delivery was late.

use serde::{Deserialize, Serialize};

use crate::wire::{MessageId, Reason, Rules};

/// The weekly limit counts requests within this sliding window.
pub const WEEK_SECS: u64 = 7 * 24 * 60 * 60;

/// One request as seen by either side.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct Entry {
    #[serde(with = "crate::hex")]
    pub id: MessageId,
    /// Sending time of the request.
    pub at: u64,
    /// Time of the manual response, once there is one.
    pub answered_at: Option<u64>,
    /// Reason of the reported response, once one was sent or received.
    pub reported: Option<Reason>,
    /// Expired under the rules that applied before they changed: stays
    /// closed even if a longer expiry time would reopen it.
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub expired: bool,
}

/// A response to a request this device does not know yet: sent from
/// another own device, whose note (`requested`, `sat_asked`,
/// `home_requested`) may arrive after the response.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct HeldResponse {
    #[serde(with = "crate::hex")]
    pub request: MessageId,
    /// Sending time of the response.
    pub at: u64,
    /// The reason of a reported response; `None` for a manual one.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub reported: Option<Reason>,
}

/// A request that was discarded only because another one was open when it
/// arrived (`wire-format.md`, "Rules for requests", answers that arrive
/// late).
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct Held {
    #[serde(with = "crate::hex")]
    pub id: MessageId,
    /// Sending time of the request.
    pub at: u64,
}

/// Requests held at most, per contact; the oldest gives way.
pub const MAX_HELD: usize = 4;

/// History of requests in one direction between two people.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct Ledger {
    /// Requests of the last week and any still open, oldest first.
    pub entries: Vec<Entry>,
    /// Time of the latest manual response, kept beyond the week because the
    /// minimum interval may be longer.
    pub last_answer: Option<u64>,
    /// Requests discarded because another one was open, until they expire:
    /// a manual answer from another own device that arrives after them may
    /// show that the open one was answered before they were sent.
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub held: Vec<Held>,
    /// Responses to requests not known yet, until they could no longer
    /// count.
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub held_responses: Vec<HeldResponse>,
}

impl Ledger {
    /// Earliest time at which the next request is allowed.
    ///
    /// A request at `now` is allowed if the result is at most `now`. Returns
    /// [`u64::MAX`] if the weekly limit is zero.
    pub fn next_allowed(&self, rules: &Rules, now: u64) -> u64 {
        // Each of the three conditions, once met, stays met until the next
        // request or response. So the latest of them is the answer.
        let open = self.open(rules, now).map_or(0, |e| expiry(e, rules));
        let interval = self.last_answer.map_or(0, |at| {
            at.saturating_add(minutes(rules.min_interval_minutes))
        });
        let limit = usize::from(rules.weekly_limit);
        let in_week: Vec<u64> = self
            .entries
            .iter()
            .map(|e| e.at)
            .filter(|&at| now < at.saturating_add(WEEK_SECS))
            .collect();
        let weekly = match in_week.len().checked_sub(limit) {
            None => 0,
            Some(_) if limit == 0 => u64::MAX,
            // Entries are sorted, so after this one leaves the window, fewer
            // than `limit` remain.
            Some(excess) => in_week[excess].saturating_add(WEEK_SECS),
        };
        open.max(interval).max(weekly)
    }

    /// The open request, if any: not manually answered and not expired.
    pub fn open(&self, rules: &Rules, now: u64) -> Option<&Entry> {
        self.entries
            .iter()
            .find(|e| e.answered_at.is_none() && !e.expired && now < expiry(e, rules))
    }

    /// Before the rules change: requests that expired under the old ones
    /// stay closed.
    pub fn close_expired(&mut self, rules: &Rules, now: u64) {
        for e in &mut self.entries {
            if e.answered_at.is_none() && now >= expiry(e, rules) {
                e.expired = true;
            }
        }
    }

    /// Keeps a response to a request not known yet; at most one manual and
    /// one reported per request, at most [`MAX_HELD`] in all.
    pub fn hold_response(&mut self, response: HeldResponse) {
        let same = |h: &HeldResponse| {
            h.request == response.request && h.reported.is_some() == response.reported.is_some()
        };
        if self.held_responses.iter().any(same) {
            return;
        }
        if self.held_responses.len() == MAX_HELD {
            self.held_responses.remove(0);
        }
        self.held_responses.push(response);
    }

    /// Takes the held responses to `request`, the reported one first.
    pub fn take_responses(&mut self, request: &MessageId) -> Vec<HeldResponse> {
        let (mut taken, kept): (Vec<_>, Vec<_>) = std::mem::take(&mut self.held_responses)
            .into_iter()
            .partition(|h| &h.request == request);
        self.held_responses = kept;
        taken.sort_by_key(|h| h.reported.is_none());
        taken
    }

    /// Looks up a request that has not expired, answered or not.
    pub fn current_mut(&mut self, id: &MessageId, rules: &Rules, now: u64) -> Option<&mut Entry> {
        self.entries
            .iter_mut()
            .find(|e| &e.id == id && now < expiry(e, rules))
    }

    /// Records a request that was accepted or sent at `at`.
    pub fn record(&mut self, id: MessageId, at: u64) {
        self.insert(Entry {
            id,
            at,
            answered_at: None,
            reported: None,
            expired: false,
        });
    }

    /// Inserts an entry, keeping the entries sorted by time.
    pub fn insert(&mut self, entry: Entry) {
        let pos = self.entries.partition_point(|e| e.at <= entry.at);
        self.entries.insert(pos, entry);
    }

    /// Marks a request as manually answered at `at`. Returns `false` for an
    /// unknown or already answered request.
    pub fn answer(&mut self, id: &MessageId, at: u64) -> bool {
        let Some(entry) = self
            .entries
            .iter_mut()
            .find(|e| &e.id == id && e.answered_at.is_none())
        else {
            return false;
        };
        entry.answered_at = Some(at);
        self.last_answer = Some(self.last_answer.map_or(at, |last| last.max(at)));
        true
    }

    /// Whether a request sent at `at` passed the rules as they stood at
    /// that moment: a request sent before it counts as open until its manual
    /// answer, if that came later; only answers up to `at` count for the
    /// minimum interval.
    pub fn allows_at(&self, rules: &Rules, at: u64) -> bool {
        let open = self
            .entries
            .iter()
            .any(|e| e.at <= at && at < expiry(e, rules) && e.answered_at.is_none_or(|t| t > at));
        let last_answer = self
            .entries
            .iter()
            .filter_map(|e| e.answered_at)
            .chain(self.last_answer)
            .filter(|&t| t <= at)
            .max();
        let interval =
            last_answer.is_some_and(|t| at < t.saturating_add(minutes(rules.min_interval_minutes)));
        let in_week = self
            .entries
            .iter()
            .filter(|e| e.at <= at && at < e.at.saturating_add(WEEK_SECS))
            .count();
        !open && !interval && in_week < usize::from(rules.weekly_limit)
    }

    /// Keeps a request discarded because another one was open.
    pub fn hold(&mut self, id: MessageId, at: u64) {
        if self.held.iter().any(|h| h.id == id) {
            return;
        }
        if self.held.len() == MAX_HELD {
            self.held.remove(0);
        }
        self.held.push(Held { id, at });
    }

    /// After a manual answer: accepts the held requests that the rules
    /// allowed when they were sent, oldest first, and returns them.
    pub fn release(&mut self, rules: &Rules, now: u64) -> Vec<MessageId> {
        let mut held = std::mem::take(&mut self.held);
        held.retain(|h| now < h.at.saturating_add(minutes(rules.expiry_minutes)));
        held.sort_by_key(|h| h.at);
        let mut released = Vec::new();
        for h in held {
            if self.entries.iter().any(|e| e.id == h.id) {
                continue;
            }
            if self.allows_at(rules, h.at) {
                self.record(h.id, h.at);
                released.push(h.id);
            } else {
                self.held.push(h);
            }
        }
        released
    }

    /// Forgets requests that neither count for the weekly limit nor are open.
    pub fn prune(&mut self, rules: &Rules, now: u64) {
        self.held
            .retain(|h| now < h.at.saturating_add(minutes(rules.expiry_minutes)));
        self.held_responses
            .retain(|h| now < h.at.saturating_add(minutes(rules.expiry_minutes)));
        self.entries.retain(|e| {
            let in_week = now < e.at.saturating_add(WEEK_SECS);
            let open = e.answered_at.is_none() && !e.expired && now < expiry(e, rules);
            in_week || open
        });
    }
}

fn minutes(m: u32) -> u64 {
    u64::from(m) * 60
}

fn expiry(entry: &Entry, rules: &Rules) -> u64 {
    entry.at.saturating_add(minutes(rules.expiry_minutes))
}

#[cfg(test)]
mod tests {
    use super::{Ledger, WEEK_SECS};
    use crate::wire::Rules;

    const T: u64 = 1_794_600_000;
    const HOUR: u64 = 3600;

    fn answer(ledger: &mut Ledger, index: usize, at: u64) {
        let id = ledger.entries[index].id;
        assert!(ledger.answer(&id, at));
    }

    #[test]
    fn empty_ledger_allows_a_request() {
        assert!(Ledger::default().next_allowed(&Rules::DEFAULT, T) <= T);
    }

    #[test]
    fn open_request_blocks_until_expiry() {
        let mut ledger = Ledger::default();
        ledger.record([1; 16], T);
        assert_eq!(
            ledger.next_allowed(&Rules::DEFAULT, T + HOUR),
            T + 24 * HOUR
        );
        assert!(ledger.open(&Rules::DEFAULT, T + 24 * HOUR).is_none());
        assert!(ledger.next_allowed(&Rules::DEFAULT, T + 24 * HOUR) <= T + 24 * HOUR);
    }

    #[test]
    fn manual_answer_starts_minimum_interval() {
        let mut ledger = Ledger::default();
        ledger.record([1; 16], T);
        answer(&mut ledger, 0, T + HOUR);
        assert!(ledger.open(&Rules::DEFAULT, T + HOUR).is_none());
        assert_eq!(ledger.next_allowed(&Rules::DEFAULT, T + HOUR), T + 7 * HOUR);
    }

    #[test]
    fn reported_answer_keeps_request_open() {
        let mut ledger = Ledger::default();
        ledger.record([1; 16], T);
        ledger.entries[0].reported = Some(crate::wire::Reason::new("schläft").unwrap());
        assert!(ledger.open(&Rules::DEFAULT, T + HOUR).is_some());
    }

    #[test]
    fn weekly_limit_counts_sliding_seven_days() {
        let rules = Rules {
            min_interval_minutes: 0,
            expiry_minutes: 60,
            weekly_limit: 3,
        };
        let mut ledger = Ledger::default();
        for (i, at) in [T, T + 10 * HOUR, T + 20 * HOUR].into_iter().enumerate() {
            assert!(ledger.next_allowed(&rules, at) <= at);
            ledger.record([i as u8; 16], at);
            answer(&mut ledger, i, at + 1);
        }
        // The fourth request waits until the first one leaves the window.
        assert_eq!(ledger.next_allowed(&rules, T + 30 * HOUR), T + WEEK_SECS);
        assert!(ledger.next_allowed(&rules, T + WEEK_SECS) <= T + WEEK_SECS);
    }

    #[test]
    fn unanswered_expired_requests_count_too() {
        let rules = Rules {
            min_interval_minutes: 0,
            expiry_minutes: 60,
            weekly_limit: 1,
        };
        let mut ledger = Ledger::default();
        ledger.record([1; 16], T);
        assert_eq!(ledger.next_allowed(&rules, T + 2 * HOUR), T + WEEK_SECS);
    }

    #[test]
    fn weekly_limit_zero_never_allows() {
        let rules = Rules {
            weekly_limit: 0,
            ..Rules::DEFAULT
        };
        assert_eq!(Ledger::default().next_allowed(&rules, T), u64::MAX);
    }

    #[test]
    fn minimum_interval_may_exceed_a_week() {
        let rules = Rules {
            min_interval_minutes: 10 * 24 * 60,
            ..Rules::DEFAULT
        };
        let mut ledger = Ledger::default();
        ledger.record([1; 16], T);
        answer(&mut ledger, 0, T);
        ledger.prune(&rules, T + 8 * 24 * HOUR);
        assert!(ledger.entries.is_empty());
        assert_eq!(
            ledger.next_allowed(&rules, T + 8 * 24 * HOUR),
            T + 10 * 24 * HOUR
        );
    }

    #[test]
    fn prune_keeps_open_and_recent_requests() {
        let rules = Rules {
            expiry_minutes: 10 * 24 * 60,
            ..Rules::DEFAULT
        };
        let mut ledger = Ledger::default();
        ledger.record([1; 16], T);
        ledger.record([2; 16], T + HOUR);
        answer(&mut ledger, 1, T + 2 * HOUR);
        ledger.prune(&rules, T + 8 * 24 * HOUR);
        assert_eq!(ledger.entries.len(), 1);
        assert_eq!(ledger.entries[0].id, [1; 16]);
    }

    #[test]
    fn record_keeps_entries_sorted() {
        let mut ledger = Ledger::default();
        ledger.record([2; 16], T + 5);
        ledger.record([1; 16], T);
        assert_eq!(ledger.entries[0].id, [1; 16]);
    }

    #[test]
    fn a_held_request_is_released_only_if_the_open_one_was_answered_before_it() {
        let rules = Rules {
            min_interval_minutes: 0,
            ..Rules::DEFAULT
        };
        let mut ledger = Ledger::default();
        ledger.record([1; 16], T);
        assert!(!ledger.allows_at(&rules, T + 100));
        ledger.hold([2; 16], T + 100);
        ledger.hold([3; 16], T + 300);
        ledger.hold([3; 16], T + 300);
        assert_eq!(ledger.held.len(), 2);

        // Answered at T + 200: after the first held one, before the second.
        assert!(ledger.answer(&[1; 16], T + 200));
        assert_eq!(ledger.release(&rules, T + 400), vec![[3; 16]]);
        assert_eq!(ledger.open(&rules, T + 400).map(|e| e.id), Some([3; 16]));
        assert_eq!(ledger.held.len(), 1);
        // Expired held requests are forgotten.
        ledger.prune(&rules, T + 100 + 24 * HOUR);
        assert!(ledger.held.is_empty());
    }

    #[test]
    fn a_held_request_still_obeys_the_interval_and_the_weekly_limit() {
        let mut ledger = Ledger::default();
        ledger.record([1; 16], T);
        ledger.answer(&[1; 16], T + HOUR);
        // Within the 6 hours after the answer.
        assert!(!ledger.allows_at(&Rules::DEFAULT, T + 2 * HOUR));
        assert!(ledger.allows_at(&Rules::DEFAULT, T + 7 * HOUR));
        let one_a_week = Rules {
            weekly_limit: 1,
            ..Rules::DEFAULT
        };
        assert!(!ledger.allows_at(&one_a_week, T + 7 * HOUR));
    }

    #[test]
    fn at_most_max_held_are_kept() {
        let mut ledger = Ledger::default();
        for i in 0..=super::MAX_HELD as u8 {
            ledger.hold([i; 16], T + u64::from(i));
        }
        assert_eq!(ledger.held.len(), super::MAX_HELD);
        assert_eq!(ledger.held[0].id, [1; 16]);
    }
}
