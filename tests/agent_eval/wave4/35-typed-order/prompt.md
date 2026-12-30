Use the bundled `validate` package to parse the first argument as
`Order { sku: String, quantity: Int }`. Require both fields, SKU length at
least 2 Unicode scalars, and quantity between 1 and 8 inclusive. Print
`sku|quantity` on success and `invalid` otherwise. Use
`validate::json<Order>` with field rules.
