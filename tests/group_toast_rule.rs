// Group-call toast wording test against the real helper viewmodel projection.
//
// The demo helper's only group DM has 4 people ("Game Night": Alex, Sam, Jo, Mia -> " +1"
// overflow), so the 3-name no-" +N" wording cannot be driven through `--demo`. This small test
// includes `helper/src/viewmodel.rs` directly (with a stub images registry, not used by
// `incoming_call_notify`), builds synthetic 3-, 4- and 5-person group DM states and asserts the
// exact wording:
//   3 names:  "Alex started a group call · Alex, Sam, Jo"       (NO " +N")
//   4 names:  "Alex started a group call · Alex, Sam, Jo +1"
//   5 names:  "Alex started a group call · Alex, Sam, Jo +2"
// plus the DM wording "Alex is calling you", kind, and duration.
//
// Compiled and run by tests/run_group_toast_test.sh (uses the helper's already-built rlibs).
#![allow(dead_code, unused_imports, unused_variables)]

mod images {
    use model::Id;
    pub fn avatar_url(_: Id, _: &str) -> Option<String> {
        None
    }
    pub fn guild_icon_url(_: Id, _: &str) -> Option<String> {
        None
    }
    pub fn group_icon_url(_: Id, _: &str) -> Option<String> {
        None
    }
    pub struct MediaFrameInfo {
        pub id: u32,
        pub width: u32,
        pub height: u32,
        pub animated: bool,
    }
    pub struct Registry;
    impl Registry {
        pub fn id_for(&self, _url: Option<String>) -> u32 {
            0
        }
        pub fn emoji_id_lazy(&self, _id: Id, _animated: bool) -> u32 {
            0
        }
        pub fn media_id(
            &self,
            _url: &str,
            _orig_w: u32,
            _orig_h: u32,
            _animated_hint: bool,
        ) -> MediaFrameInfo {
            MediaFrameInfo {
                id: 0,
                width: 0,
                height: 0,
                animated: false,
            }
        }
    }
}

#[path = "../helper/src/viewmodel.rs"]
mod viewmodel;

use model::{Id, User};

fn mk_user(base: &User, id: u64, name: &str) -> User {
    let mut u = base.clone();
    u.id = Id(id);
    u.name = name.to_owned();
    u.username = None;
    u
}

fn main() {
    let mut state = test_support::demo_state();
    let base = state.user.clone().expect("own user in fixture");
    let gid = Id(29);
    {
        let ch = state
            .channels
            .iter_mut()
            .find(|c| c.id == gid)
            .expect("group DM fixture");
        assert_eq!(ch.kind, 3, "fixture channel 29 is a group DM");
        ch.recipients = vec![
            mk_user(&base, 1001, "Alex"),
            mk_user(&base, 1002, "Sam"),
            mk_user(&base, 1003, "Jo"),
        ];
    }

    let images = images::Registry;

    // 3 names: exact wording without any "+N" overflow suffix.
    let spec = viewmodel::incoming_call_notify(&state, gid, &images).expect("group call notify");
    assert_eq!(spec.kind, "call_group");
    assert_eq!(
        spec.title, "Alex started a group call · Alex, Sam, Jo",
        "3-name group call title"
    );
    assert_eq!(spec.text, "");
    assert_eq!(spec.duration_ms, 6000);
    assert_eq!(spec.channel, gid);
    assert_eq!(spec.avatar, 0, "stub registry has no avatar images");

    // 4 names: first 3 names then " +1".
    state
        .channels
        .iter_mut()
        .find(|c| c.id == gid)
        .unwrap()
        .recipients
        .push(mk_user(&base, 1004, "Mia"));
    let spec4 =
        viewmodel::incoming_call_notify(&state, gid, &images).expect("group call notify 4");
    assert_eq!(
        spec4.title, "Alex started a group call · Alex, Sam, Jo +1",
        "4-name group call title"
    );

    // 5 names: first 3 names then " +2".
    state
        .channels
        .iter_mut()
        .find(|c| c.id == gid)
        .unwrap()
        .recipients
        .push(mk_user(&base, 1005, "Riley"));
    let spec5 =
        viewmodel::incoming_call_notify(&state, gid, &images).expect("group call notify 5");
    assert_eq!(
        spec5.title, "Alex started a group call · Alex, Sam, Jo +2",
        "5-name group call title"
    );

    // 1-to-1 DM wording stays "Alex is calling you".
    let dm_id = Id(22);
    state
        .channels
        .iter_mut()
        .find(|c| c.id == dm_id)
        .expect("DM fixture")
        .recipients = vec![mk_user(&base, 1001, "Alex")];
    let dm = viewmodel::incoming_call_notify(&state, dm_id, &images).expect("DM call notify");
    assert_eq!(dm.kind, "call_dm");
    assert_eq!(dm.title, "Alex is calling you");
    assert_eq!(dm.channel, dm_id);

    println!("group_toast_rule: 3/4/5-name group call wording + DM wording exact");
}
