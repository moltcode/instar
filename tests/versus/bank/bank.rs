use std::sync::mpsc::{Receiver, Sender, channel};
use std::thread;

type Request = (i64, Sender<i64>);

fn bank(requests: Receiver<Request>) {
    let mut balance = 0;
    for (amount, reply) in requests {
        balance += amount;
        reply.send(balance).unwrap();
    }
}

fn deposit(account: &Sender<Request>, amount: i64) -> i64 {
    let (reply, answer) = channel();
    account.send((amount, reply)).unwrap();
    answer.recv().unwrap()
}

fn main() {
    let (account, requests) = channel();
    thread::spawn(move || bank(requests));
    thread::scope(|visits| {
        for _ in 0..4 {
            let account = account.clone();
            visits.spawn(move || {
                for _ in 0..25000 {
                    deposit(&account, 1);
                }
            });
        }
    });
    println!("{}", deposit(&account, 0));
}
