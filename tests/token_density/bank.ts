import { once } from "node:events"
import { isMainThread, parentPort, Worker } from "node:worker_threads"

if (isMainThread) {
  let balance = 0
  await Promise.all(Array.from({ length: 4 }, () => {
    const customer = new Worker(process.argv[1])
    customer.on("message", (amount: number) => {
      balance += amount
      customer.postMessage(balance)
    })
    return once(customer, "exit")
  }))
  console.log(balance)
} else {
  const account = parentPort!
  for (let visit = 0; visit < 25000; visit++) {
    account.postMessage(1)
    await once(account, "message")
  }
  account.close()
}
