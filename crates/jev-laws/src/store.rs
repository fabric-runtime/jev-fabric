//! The storage format marker (`crates/jev-core/src/store.rs` and
//! `crates/jev-fabric/src/store/`).

use std::fs;
use std::path::PathBuf;

use gdp_wired::prelude::*;
use jev_core::store as real;
use jev_fabric::store as host;

use crate::kit::{held, held_exhaustive, Agreement, Broken, Entry, Rng};

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum MarkerKind {
    None = 0,
    Unreadable = 1,
    Zero = 2,
    Current = 3,
    Newer = 4,
}

const ALL_MARKERS: [MarkerKind; 5] = [
    MarkerKind::None,
    MarkerKind::Unreadable,
    MarkerKind::Zero,
    MarkerKind::Current,
    MarkerKind::Newer,
];

fn texts_for(k: MarkerKind) -> &'static [&'static str] {
    match k {
        MarkerKind::None => &[""],
        MarkerKind::Unreadable => &[
            "not json",
            "{\"store\":1.0}",
            "{\"store\":\"1\"}",
            "{\"other\":1}",
            "{\"store\":1,\"store\":1}",
            "[1]",
            "{\"store\":-1}",
            "{\"store\":0001}",
        ],
        MarkerKind::Zero => &["{\"store\":0}", " {\"store\":0} "],
        MarkerKind::Current => &[
            real::MARKER,
            "{\"store\":1}",
            " {\"store\":1,\"note\":\"x\"} ",
            "{\"note\":\"x\",\"store\":1}",
        ],
        MarkerKind::Newer => &[
            "{\"store\":2}\n",
            "{\"store\":3,\"note\":\"later\"}",
            "{\"store\":281474976710655}",
        ],
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn StoreDecision {
        inputs { marker: MarkerKind, mutating: bool, created: bool }
        returns {
            adopt: bool = marker == MarkerKind::None && (mutating || created),
            refuse: bool = marker == MarkerKind::Unreadable || marker == MarkerKind::Zero || marker == MarkerKind::Newer,
        }
        law newer_refused("newer_store_is_refused: by every verb, never adopted") {
            (marker == MarkerKind::Newer) => (out.refuse && !out.adopt)
        }
        law current_accepted("current_store_is_accepted: used as is") {
            (marker == MarkerKind::Current) => (!out.refuse && !out.adopt)
        }
        law writer_adopts("writer_adopts_unmarked_home") {
            (marker == MarkerKind::None && mutating) => out.adopt
        }
        law reader_leaves("reader_leaves_old_home_unmarked") {
            (marker == MarkerKind::None && !mutating && !created) => (!out.adopt && !out.refuse)
        }
        law marked_never_adopted("a marked home is never adopted (never rewritten)") {
            (marker != MarkerKind::None) => !out.adopt
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn StoreDecisionSloppy {
        inputs { marker: MarkerKind, mutating: bool, created: bool }
        returns {
            adopt: bool = (marker == MarkerKind::None && (mutating || created)) || (marker == MarkerKind::Newer && mutating),
            refuse: bool = (marker == MarkerKind::Unreadable || marker == MarkerKind::Zero || marker == MarkerKind::Newer) && (!mutating || marker != MarkerKind::Newer),
        }
        law newer_refused("newer_store_is_refused: by every verb, never adopted") {
            (marker == MarkerKind::Newer) => (out.refuse && !out.adopt)
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn StoreVersion {
        inputs { n: Nat }
        returns {
            accept: bool = n == 1,
            refuse: bool = n != 1,
        }
        law newer_refused("newer_store_is_refused: every store number past 1") {
            (n >= 2) => (out.refuse && !out.accept)
        }
        law zero_refused("store 0 is not a format any release wrote") {
            (n == 0) => out.refuse
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn StoreVersionSloppy {
        inputs { n: Nat }
        returns {
            accept: bool = n == 1,
            refuse: bool = n == 0,
        }
        law newer_refused("newer_store_is_refused: every store number past 1") {
            (n >= 2) => (out.refuse && !out.accept)
        }
    }
}

fn decide_held() -> Agreement {
    let mut checked = 0usize;
    for variant in 0..7usize {
        for &marker in &ALL_MARKERS {
            let texts = texts_for(marker);
            let txt = texts[variant % texts.len()];
            for mutating in [false, true] {
                for created in [false, true] {
                    let answer = format!("{}{txt}", if created { "+" } else { "=" });
                    let d = real::decide(&answer, mutating);
                    let got_adopt = matches!(d, real::Decision::Adopt);
                    let got_refuse = matches!(d, real::Decision::Refuse(_));
                    let want = StoreDecision::run(&StoreDecisionInput {
                        marker,
                        mutating,
                        created,
                    });
                    if got_adopt != want.adopt || got_refuse != want.refuse {
                        return Agreement::fail(
                            checked,
                            format!("decide({answer:?}, {mutating}) mismatch"),
                        );
                    }
                    checked += 1;
                }
            }
        }
    }
    Agreement::exhaustive(checked)
}

fn version_held() -> Agreement {
    let mut r = Rng::new(11);
    let mut checked = 0usize;
    for _ in 0..3000 {
        let pool = [
            0u64,
            1,
            2,
            3,
            1u64 << 32,
            281_474_976_710_655,
            r.next(1_000_000_000) as u64,
        ];
        let n = pool[r.next(pool.len())];
        let shown = n.to_string();
        let d = real::versioned(n, &shown);
        let got_accept = matches!(d, real::Decision::Accept);
        let got_refuse = matches!(d, real::Decision::Refuse(_));
        let want = StoreVersion::run(&StoreVersionInput { n });
        if got_accept != want.accept || got_refuse != want.refuse {
            return Agreement::fail(checked, format!("versioned({n}) mismatch"));
        }
        checked += 1;
    }
    Agreement::ok(checked)
}

fn host_held() -> Agreement {
    let tmp_root = fs::canonicalize(std::env::temp_dir()).unwrap_or_else(|_| std::env::temp_dir());
    let base: PathBuf = tmp_root.join(format!("jev-laws-store-{}", std::process::id()));
    let _ = fs::remove_dir_all(&base);
    let mut r = Rng::new(7);
    let mut checked = 0usize;
    let res = (|| -> Agreement {
        for t in 0..60 {
            let kind = ALL_MARKERS[r.next(ALL_MARKERS.len())];
            let texts = texts_for(kind);
            let text = texts[r.next(texts.len())];
            let mutating = r.next(2) == 0;
            let fresh = kind == MarkerKind::None && r.next(2) == 0;
            let home = base.join(t.to_string());
            if !fresh {
                if fs::create_dir_all(&home).is_err() {
                    return Agreement::fail(checked, "failed to create temp store dir");
                }
                #[cfg(unix)]
                {
                    use std::os::unix::fs::PermissionsExt;
                    let _ = fs::set_permissions(&home, fs::Permissions::from_mode(0o700));
                }
                if kind != MarkerKind::None {
                    let marker_path = home.join(host::STORE_NAME);
                    let _ = fs::write(&marker_path, text);
                    #[cfg(unix)]
                    {
                        use std::os::unix::fs::PermissionsExt;
                        let _ = fs::set_permissions(&marker_path, fs::Permissions::from_mode(0o600));
                    }
                }
            }
            let home_str = home.to_string_lossy().to_string();
            let got = host::store_attempt_at(Some(&home_str), mutating);
            let want = StoreDecision::run(&StoreDecisionInput {
                marker: kind,
                mutating,
                created: fresh,
            });
            let marker_path = home.join(host::STORE_NAME);
            let after = fs::read_to_string(&marker_path).ok();
            let got_ok = got.is_ok();
            if got_ok == want.refuse {
                return Agreement::fail(
                    checked,
                    format!("{kind:?} {text:?} mutating={mutating} fresh={fresh}: ok={got_ok}"),
                );
            }
            if let Err(e) = &got {
                if e.code != 22 {
                    return Agreement::fail(checked, format!("refused with code {}", e.code));
                }
            }
            let expected_after = if want.adopt {
                Some(real::MARKER.to_string())
            } else if kind == MarkerKind::None {
                None
            } else {
                Some(text.to_string())
            };
            if after != expected_after {
                return Agreement::fail(
                    checked,
                    format!("marker is now {after:?}, expected {expected_after:?}"),
                );
            }
            checked += 1;
        }
        Agreement::ok(checked)
    })();
    let _ = fs::remove_dir_all(&base);
    res
}

pub fn entries() -> Vec<Entry> {
    vec![
        Entry::decisions(
            "store",
            "store decision",
            StoreDecision::machine(),
            StoreDecision::laws(),
            vec![Broken::decision(
                "a writing verb that adopts (rewrites) a newer home",
                StoreDecisionSloppy::machine(),
                StoreDecisionSloppy::laws().remove(0),
            )],
            vec![
                held_exhaustive("StoreCore.decide on every combination and marker text", decide_held),
                held(
                    "Host.storeAttempt on real roots (the marker untouched unless adopted)",
                    host_held,
                ),
            ],
        ),
        Entry::decisions(
            "store",
            "store version",
            StoreVersion::machine(),
            StoreVersion::laws(),
            vec![Broken::decision(
                "store numbers past 1 accepted",
                StoreVersionSloppy::machine(),
                StoreVersionSloppy::laws().remove(0),
            )],
            vec![held("StoreCore.versioned", version_held)],
        ),
    ]
}
