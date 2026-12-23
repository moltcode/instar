from queue import Queue
from threading import Thread


def bank(requests):
    balance = 0
    while request := requests.get():
        amount, reply = request
        balance += amount
        reply.put(balance)


def deposit(account, amount):
    reply = Queue()
    account.put((amount, reply))
    return reply.get()


def customer(account, times):
    for _ in range(times):
        deposit(account, 1)


account = Queue()
Thread(target=bank, args=[account], daemon=True).start()
visits = [Thread(target=customer, args=[account, 25000]) for _ in range(4)]
for visit in visits:
    visit.start()
for visit in visits:
    visit.join()
print(deposit(account, 0))
