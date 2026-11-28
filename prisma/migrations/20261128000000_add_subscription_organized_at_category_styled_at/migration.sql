-- AlterTable
ALTER TABLE "Subscription" ADD COLUMN "organizedAt" TIMESTAMP(3);

-- AlterTable
ALTER TABLE "Category" ADD COLUMN "styledAt" TIMESTAMP(3);

-- Until now updatedAt was the only record of an edit, so it stands in for the
-- last one. That is conservative: a pulled subscription list older than it
-- leaves the row alone, and any newer list applies as usual.
UPDATE "Subscription" SET "organizedAt" = "updatedAt";
UPDATE "Category" SET "styledAt" = "updatedAt";
