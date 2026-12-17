// Keep startup failure distinct from a user's later `exit 127`.
pub struct ShellStartup {
    ready: bool,
    rescue: bool,
}

impl ShellStartup {
    pub const fn new(rescue: bool) -> Self {
        Self { ready: false, rescue }
    }

    pub fn acknowledge(&mut self, value: u8) -> bool {
        if value == b'R' && !self.rescue && !self.ready {
            self.ready = true;
            return true;
        }
        false
    }

    pub fn should_rescue(&self, status: i32) -> bool {
        !self.ready && !self.rescue && status & 0x7f == 0 && (status >> 8) & 0xff == 127
    }
}

#[cfg(test)]
mod tests {
    use super::ShellStartup;

    #[test]
    fn loader_failure_has_one_rescue_attempt() {
        assert!(ShellStartup::new(false).should_rescue(127 << 8));
        assert!(!ShellStartup::new(true).should_rescue(127 << 8));
    }

    #[test]
    fn normal_exit_and_signals_never_restart_a_session() {
        for status in [0, 1 << 8, 126 << 8, 9, 11, 0x7f] {
            assert!(!ShellStartup::new(false).should_rescue(status));
        }
        let mut startup = ShellStartup::new(false);
        assert!(!startup.acknowledge(0));
        assert!(startup.acknowledge(b'R'));
        assert!(!startup.acknowledge(b'R'));
        assert!(!startup.should_rescue(127 << 8));
    }
}
