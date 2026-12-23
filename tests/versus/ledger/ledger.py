import sys

totals = {}
bad = 0
for line in open(sys.argv[1]):
    try:
        account, amount = line.split(",")
        totals[account] = totals.get(account, 0) + int(amount)
    except ValueError:
        bad += 1
top = max(totals, key=totals.get)
print(top, totals[top])
print(bad, "bad lines")
