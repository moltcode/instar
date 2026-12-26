# Price JSON orders

Read up to 4096 bytes of JSON stdin. Expect an array of objects, each with integer
fields `qty` and `price` (price in cents). Print the sum of `qty * price`, including
zero for an empty array. Extra fields are fine. Missing or wrong types or malformed
JSON print `invalid`. All arithmetic fits Int. Example: `[{"qty":2,"price":150}]`
prints `300`.
