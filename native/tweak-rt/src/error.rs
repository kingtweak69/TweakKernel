//! Kernel results: a negative `rax` is one of these.

use core::fmt;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    NoSys,
    Fault,
    Inval,
    NoMem,
    BadHandle,
    Perm,
    Again,
    State,
    NoEnt,
    NotSup,
    Io,
    Exist,
    NoSpace,
    NotEmpty,
    Other(i64),
}

pub type Result<T> = core::result::Result<T, Error>;

impl Error {
    pub fn from_raw(v: i64) -> Error {
        match -v {
            1 => Error::NoSys,
            2 => Error::Fault,
            3 => Error::Inval,
            4 => Error::NoMem,
            5 => Error::BadHandle,
            6 => Error::Perm,
            7 => Error::Again,
            8 => Error::State,
            9 => Error::NoEnt,
            10 => Error::NotSup,
            11 => Error::Io,
            12 => Error::Exist,
            13 => Error::NoSpace,
            14 => Error::NotEmpty,
            _ => Error::Other(v),
        }
    }

    pub fn as_str(self) -> &'static str {
        match self {
            Error::NoSys => "not implemented",
            Error::Fault => "bad address",
            Error::Inval => "invalid argument",
            Error::NoMem => "out of memory or slots",
            Error::BadHandle => "bad handle",
            Error::Perm => "permission denied",
            Error::Again => "try again",
            Error::State => "not possible in this state",
            Error::NoEnt => "not found",
            Error::NotSup => "not supported",
            Error::Io => "I/O error",
            Error::Exist => "already exists",
            Error::NoSpace => "volume full",
            Error::NotEmpty => "directory not empty",
            Error::Other(_) => "unknown error",
        }
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.as_str())
    }
}

/// Turns a raw syscall result into `Ok(value)` or the error.
pub fn check(v: i64) -> Result<i64> {
    if v < 0 {
        Err(Error::from_raw(v))
    } else {
        Ok(v)
    }
}
