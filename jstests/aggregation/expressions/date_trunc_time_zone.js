import {assertDropCollection} from "jstests/libs/collection_drop_recreate.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";

const coll = db[jsTestName()];
const copiesOfEachDate = 3;

const knownAnswers = [
    {
        description: "last second of 29 Dec 2011 in Samoa, before 30 Dec is skipped",
        options: {unit: "day", timezone: "Pacific/Apia"},
        date: ISODate("2011-12-30T09:59:59Z"),
        expected: ISODate("2011-12-29T10:00:00Z"),
    },
    {
        description: "first instant of 31 Dec 2011 in Samoa, right after 30 Dec is skipped",
        options: {unit: "day", timezone: "Pacific/Apia"},
        date: ISODate("2011-12-30T10:00:00Z"),
        expected: ISODate("2011-12-30T10:00:00Z"),
    },
    {
        description: "afternoon of 31 Dec 2011 in Samoa",
        options: {unit: "day", timezone: "Pacific/Apia"},
        date: ISODate("2011-12-31T03:00:00Z"),
        expected: ISODate("2011-12-30T10:00:00Z"),
    },
    {
        description: "two-day range in Samoa whose first day is the skipped 30 Dec 2011",
        options: {unit: "day", binSize: 2, timezone: "Pacific/Apia"},
        date: ISODate("2011-12-31T03:00:00Z"),
        expected: ISODate("2011-12-30T10:00:00Z"),
    },
    {
        description: "three-day range in Samoa that contains the skipped 30 Dec 2011",
        options: {unit: "day", binSize: 3, timezone: "Pacific/Apia"},
        date: ISODate("2011-12-31T03:00:00Z"),
        expected: ISODate("2011-12-29T10:00:00Z"),
    },
    {
        description: "week in Samoa that contains the skipped 30 Dec 2011",
        options: {unit: "week", startOfWeek: "monday", timezone: "Pacific/Apia"},
        date: ISODate("2011-12-31T03:00:00Z"),
        expected: ISODate("2011-12-26T10:00:00Z"),
    },
    {
        description: "week in Samoa that would start on the skipped Friday 30 Dec 2011",
        options: {unit: "week", startOfWeek: "friday", timezone: "Pacific/Apia"},
        date: ISODate("2011-12-31T03:00:00Z"),
        expected: ISODate("2011-12-30T10:00:00Z"),
    },
    {
        description: "December 2011 in Samoa, seen from after the skipped day",
        options: {unit: "month", timezone: "Pacific/Apia"},
        date: ISODate("2011-12-31T03:00:00Z"),
        expected: ISODate("2011-12-01T10:00:00Z"),
    },
    {
        description: "2012 in Samoa, the first year on the new side of the date line",
        options: {unit: "year", timezone: "Pacific/Apia"},
        date: ISODate("2012-06-01T00:00:00Z"),
        expected: ISODate("2011-12-31T10:00:00Z"),
    },
    {
        description: "last second of the first 4 Jul 1892 in Samoa, a day that happened twice",
        options: {unit: "day", timezone: "Pacific/Apia"},
        date: ISODate("1892-07-04T11:26:55Z"),
        expected: ISODate("1892-07-03T11:26:56Z"),
    },
    {
        description: "first instant of the second 4 Jul 1892 in Samoa, a day that happened twice",
        options: {unit: "day", timezone: "Pacific/Apia"},
        date: ISODate("1892-07-04T11:26:56Z"),
        expected: ISODate("1892-07-03T11:26:56Z"),
    },
    {
        description: "last second of 20 Aug 1993 in Kwajalein, before 21 Aug is skipped",
        options: {unit: "day", timezone: "Pacific/Kwajalein"},
        date: ISODate("1993-08-21T11:59:59Z"),
        expected: ISODate("1993-08-20T12:00:00Z"),
    },
    {
        description: "first instant of 22 Aug 1993 in Kwajalein, right after 21 Aug is skipped",
        options: {unit: "day", timezone: "Pacific/Kwajalein"},
        date: ISODate("1993-08-21T12:00:00Z"),
        expected: ISODate("1993-08-21T12:00:00Z"),
    },
    {
        description: "last second of 7 Mar 2020 in Havana, before clocks jump from 00:00 to 01:00",
        options: {unit: "day", timezone: "America/Havana"},
        date: ISODate("2020-03-08T04:59:59Z"),
        expected: ISODate("2020-03-07T05:00:00Z"),
    },
    {
        description: "first instant of 8 Mar 2020 in Havana, a day with no midnight",
        options: {unit: "day", timezone: "America/Havana"},
        date: ISODate("2020-03-08T05:00:00Z"),
        expected: ISODate("2020-03-08T05:00:00Z"),
    },
    {
        description: "noon on 8 Mar 2020 in Havana, a day with no midnight",
        options: {unit: "day", timezone: "America/Havana"},
        date: ISODate("2020-03-08T16:00:00Z"),
        expected: ISODate("2020-03-08T05:00:00Z"),
    },
    {
        description: "week in Havana that starts on Sunday 8 Mar 2020, a day with no midnight",
        options: {unit: "week", startOfWeek: "sunday", timezone: "America/Havana"},
        date: ISODate("2020-03-10T16:00:00Z"),
        expected: ISODate("2020-03-08T05:00:00Z"),
    },
    // The three 2020-11-01T05:00:00Z results below are "wrong" but capture the current behavior.
    // Clocks in Havana fell back from 01:00 to 00:00, so 1 Nov 2020 had two midnights and
    // started at the first one (04:00Z). $dateTrunc returns the second one (05:00Z) instead,
    // which is later than the first 00:30 input.
    {
        description:
            "first 00:30 on 1 Nov 2020 in Havana, before clocks fall back from 01:00 to 00:00",
        options: {unit: "day", timezone: "America/Havana"},
        date: ISODate("2020-11-01T04:30:00Z"),
        expected: ISODate("2020-11-01T05:00:00Z"),
    },
    {
        description:
            "second 00:30 on 1 Nov 2020 in Havana, after clocks fall back from 01:00 to 00:00",
        options: {unit: "day", timezone: "America/Havana"},
        date: ISODate("2020-11-01T05:30:00Z"),
        expected: ISODate("2020-11-01T05:00:00Z"),
    },
    {
        description: "last second of 31 Oct 2020 in Havana",
        options: {unit: "day", timezone: "America/Havana"},
        date: ISODate("2020-11-01T03:59:59Z"),
        expected: ISODate("2020-10-31T04:00:00Z"),
    },
    {
        description: "November 2020 in Havana, whose first midnight happens twice",
        options: {unit: "month", timezone: "America/Havana"},
        date: ISODate("2020-11-01T05:30:00Z"),
        expected: ISODate("2020-11-01T05:00:00Z"),
    },
    {
        description:
            "first 23:30 on 17 Feb 2018 in Sao Paulo, before clocks fall back from 00:00 to 23:00",
        options: {unit: "day", timezone: "America/Sao_Paulo"},
        date: ISODate("2018-02-18T01:30:00Z"),
        expected: ISODate("2018-02-17T02:00:00Z"),
    },
    {
        description:
            "second 23:30 on 17 Feb 2018 in Sao Paulo, after clocks fall back from 00:00 to 23:00",
        options: {unit: "day", timezone: "America/Sao_Paulo"},
        date: ISODate("2018-02-18T02:30:00Z"),
        expected: ISODate("2018-02-17T02:00:00Z"),
    },
    {
        description: "23:29:59 on 30 Mar 1919 in Toronto, before clocks jump from 23:30 to 00:30",
        options: {unit: "day", timezone: "America/Toronto"},
        date: ISODate("1919-03-31T04:29:59Z"),
        expected: ISODate("1919-03-30T05:00:00Z"),
    },
    // The two 1919-03-31T05:00:00Z results below are "wrong" but capture the current behavior.
    // Clocks in Toronto jumped from 23:30 to 00:30, so 31 Mar 1919 started at 00:30 local time
    // (04:30Z). $dateTrunc returns 05:00Z instead, which is later than the 00:30 input.
    {
        description: "00:30 on 31 Mar 1919 in Toronto, right after clocks jump over midnight",
        options: {unit: "day", timezone: "America/Toronto"},
        date: ISODate("1919-03-31T04:30:00Z"),
        expected: ISODate("1919-03-31T05:00:00Z"),
    },
    {
        description: "noon on 31 Mar 1919 in Toronto, a day whose midnight was skipped",
        options: {unit: "day", timezone: "America/Toronto"},
        date: ISODate("1919-03-31T16:00:00Z"),
        expected: ISODate("1919-03-31T05:00:00Z"),
    },
    {
        description: "March 1919 in Toronto",
        options: {unit: "month", timezone: "America/Toronto"},
        date: ISODate("1919-03-31T16:00:00Z"),
        expected: ISODate("1919-03-01T05:00:00Z"),
    },
    {
        description: "01:59:59 on 4 Oct 2020 on Lord Howe, before a 30-minute clock change",
        options: {unit: "day", timezone: "Australia/Lord_Howe"},
        date: ISODate("2020-10-03T15:29:59Z"),
        expected: ISODate("2020-10-03T13:30:00Z"),
    },
    {
        description: "02:30 on 4 Oct 2020 on Lord Howe, right after a 30-minute clock change",
        options: {unit: "day", timezone: "Australia/Lord_Howe"},
        date: ISODate("2020-10-03T15:30:00Z"),
        expected: ISODate("2020-10-03T13:30:00Z"),
    },
    {
        description: "5 Oct 2020 on Lord Howe, the first full day at +11:00",
        options: {unit: "day", timezone: "Australia/Lord_Howe"},
        date: ISODate("2020-10-04T20:00:00Z"),
        expected: ISODate("2020-10-04T13:00:00Z"),
    },
    {
        description: "week on Lord Howe that starts on the day of a 30-minute clock change",
        options: {unit: "week", startOfWeek: "sunday", timezone: "Australia/Lord_Howe"},
        date: ISODate("2020-10-06T00:00:00Z"),
        expected: ISODate("2020-10-03T13:30:00Z"),
    },
    {
        description: "25 Oct 2020 in Dublin, where winter time is the changed time",
        options: {unit: "day", timezone: "Europe/Dublin"},
        date: ISODate("2020-10-25T12:00:00Z"),
        expected: ISODate("2020-10-24T23:00:00Z"),
    },
    {
        description: "October 2020 in Dublin",
        options: {unit: "month", timezone: "Europe/Dublin"},
        date: ISODate("2020-10-25T12:00:00Z"),
        expected: ISODate("2020-09-30T23:00:00Z"),
    },
    {
        description:
            "last quarter of 2020 in Dublin, which starts in summer time and is seen from winter time",
        options: {unit: "quarter", timezone: "Europe/Dublin"},
        date: ISODate("2020-12-25T12:00:00Z"),
        expected: ISODate("2020-09-30T23:00:00Z"),
    },
    {
        description: "a day in Kathmandu, 5 hours 45 minutes ahead of UTC",
        options: {unit: "day", timezone: "Asia/Kathmandu"},
        date: ISODate("2020-06-15T12:00:00Z"),
        expected: ISODate("2020-06-14T18:15:00Z"),
    },
    {
        description: "a month in Kathmandu, 5 hours 45 minutes ahead of UTC",
        options: {unit: "month", timezone: "Asia/Kathmandu"},
        date: ISODate("2020-06-15T12:00:00Z"),
        expected: ISODate("2020-05-31T18:15:00Z"),
    },
    {
        description: "18 Nov 1883 in New York, the last moment of local mean time",
        options: {unit: "day", timezone: "America/New_York"},
        date: ISODate("1883-11-18T16:59:59Z"),
        expected: ISODate("1883-11-18T04:56:02Z"),
    },
    {
        description: "18 Nov 1883 in New York, after standard time began at noon",
        options: {unit: "day", timezone: "America/New_York"},
        date: ISODate("1883-11-18T20:00:00Z"),
        expected: ISODate("1883-11-18T04:56:02Z"),
    },
    {
        description: "19 Nov 1883 in New York, the first full day of standard time",
        options: {unit: "day", timezone: "America/New_York"},
        date: ISODate("1883-11-19T20:00:00Z"),
        expected: ISODate("1883-11-19T05:00:00Z"),
    },
    {
        description: "1883 in New York, a year that starts in local mean time",
        options: {unit: "year", timezone: "America/New_York"},
        date: ISODate("1883-06-01T00:00:00Z"),
        expected: ISODate("1883-01-01T04:56:02Z"),
    },
    {
        description: "12 Mar 2090 in New York, a spring clock change computed from a rule",
        options: {unit: "day", timezone: "America/New_York"},
        date: ISODate("2090-03-12T12:00:00Z"),
        expected: ISODate("2090-03-12T05:00:00Z"),
    },
    {
        description: "13 Mar 2090 in New York, the day after a rule-computed clock change",
        options: {unit: "day", timezone: "America/New_York"},
        date: ISODate("2090-03-13T12:00:00Z"),
        expected: ISODate("2090-03-13T04:00:00Z"),
    },
    {
        description: "November 2090 in New York, which starts in summer time",
        options: {unit: "month", timezone: "America/New_York"},
        date: ISODate("2090-11-20T12:00:00Z"),
        expected: ISODate("2090-11-01T04:00:00Z"),
    },
    {
        description: "three-day range in New York that contains the 8 Mar 2020 clock change",
        options: {unit: "day", binSize: 3, timezone: "America/New_York"},
        date: ISODate("2020-03-08T12:00:00Z"),
        expected: ISODate("2020-03-07T05:00:00Z"),
    },
    {
        description: "seven-day range in New York that contains the 1 Nov 2020 clock change",
        options: {unit: "day", binSize: 7, timezone: "America/New_York"},
        date: ISODate("2020-11-03T12:00:00Z"),
        expected: ISODate("2020-10-31T04:00:00Z"),
    },
    {
        description:
            "two-week range in New York, weeks starting Sunday, around the 8 Mar 2020 clock change",
        options: {unit: "week", binSize: 2, startOfWeek: "sunday", timezone: "America/New_York"},
        date: ISODate("2020-03-10T12:00:00Z"),
        expected: ISODate("2020-03-01T05:00:00Z"),
    },
    {
        description:
            "week in New York starting Wednesday that contains the 1 Nov 2020 clock change",
        options: {unit: "week", startOfWeek: "wednesday", timezone: "America/New_York"},
        date: ISODate("2020-11-03T12:00:00Z"),
        expected: ISODate("2020-10-28T04:00:00Z"),
    },
    {
        description: "five-month range in New York",
        options: {unit: "month", binSize: 5, timezone: "America/New_York"},
        date: ISODate("2020-03-20T12:00:00Z"),
        expected: ISODate("2020-01-01T05:00:00Z"),
    },
    {
        description: "two-quarter range in New York",
        options: {unit: "quarter", binSize: 2, timezone: "America/New_York"},
        date: ISODate("2020-11-20T12:00:00Z"),
        expected: ISODate("2020-07-01T04:00:00Z"),
    },
    {
        description: "five-year range in New York, seen from before the year 2000 reference point",
        options: {unit: "year", binSize: 5, timezone: "America/New_York"},
        date: ISODate("1998-07-04T12:00:00Z"),
        expected: ISODate("1995-01-01T05:00:00Z"),
    },
    {
        description: "seven-day range in UTC, seen from before 1970",
        options: {unit: "day", binSize: 7, timezone: "UTC"},
        date: ISODate("1969-12-31T23:59:59Z"),
        expected: ISODate("1969-12-27T00:00:00Z"),
    },
    {
        description:
            "week in UTC starting Saturday, seen from one second before the year 2000 reference point",
        options: {unit: "week", startOfWeek: "saturday", timezone: "UTC"},
        date: ISODate("1999-12-31T23:59:59Z"),
        expected: ISODate("1999-12-25T00:00:00Z"),
    },
    {
        description: "two-week range in UTC, weeks starting Thursday",
        options: {unit: "week", binSize: 2, startOfWeek: "thursday", timezone: "UTC"},
        date: ISODate("2024-02-29T12:00:00Z"),
        expected: ISODate("2024-02-29T00:00:00Z"),
    },
    {
        description: "thousand-day range in UTC, seen from before the year 2000 reference point",
        options: {unit: "day", binSize: 1000, timezone: "UTC"},
        date: ISODate("1955-05-05T05:05:05Z"),
        expected: ISODate("1953-06-16T00:00:00Z"),
    },
    {
        description: "last second of a day at a fixed +05:30 offset",
        options: {unit: "day", timezone: "+05:30"},
        date: ISODate("2020-06-15T18:29:59Z"),
        expected: ISODate("2020-06-14T18:30:00Z"),
    },
    {
        description: "first instant of a day at a fixed +05:30 offset",
        options: {unit: "day", timezone: "+05:30"},
        date: ISODate("2020-06-15T18:30:00Z"),
        expected: ISODate("2020-06-15T18:30:00Z"),
    },
    {
        description:
            "three-week range at a fixed +05:30 offset, weeks starting Tuesday, before 2000",
        options: {unit: "week", binSize: 3, startOfWeek: "tuesday", timezone: "+05:30"},
        date: ISODate("1985-01-01T00:00:00Z"),
        expected: ISODate("1984-12-31T18:30:00Z"),
    },
    {
        description: "five-day range at a fixed -07:00 offset, before 1970",
        options: {unit: "day", binSize: 5, timezone: "-07:00"},
        date: ISODate("1969-07-20T20:17:00Z"),
        expected: ISODate("1969-07-17T07:00:00Z"),
    },
    {
        description: "last second of February 2020 at a fixed -07:00 offset",
        options: {unit: "month", timezone: "-07:00"},
        date: ISODate("2020-03-01T06:59:59Z"),
        expected: ISODate("2020-02-01T07:00:00Z"),
    },
];

describe("$dateTrunc around unusual clock changes", function () {
    before(function () {
        assertDropCollection(db, coll.getName());
        const documents = [];
        knownAnswers.forEach(({date}, caseId) => {
            for (let copy = 0; copy < copiesOfEachDate; ++copy) {
                documents.push({caseId, date});
            }
        });
        assert.commandWorked(coll.insert(documents));
    });

    after(function () {
        assertDropCollection(db, coll.getName());
    });

    knownAnswers.forEach(({description, options, date, expected}, caseId) => {
        const dateTrunc = {$dateTrunc: {date: "$date", ...options}};

        it(`${description}: as a projected field`, function () {
            const actual = coll
                .aggregate([{$match: {caseId}}, {$project: {_id: 0, truncated: dateTrunc}}])
                .toArray();
            const wanted = Array(copiesOfEachDate).fill({truncated: expected});
            assert.eq(actual, wanted, description, {options, date});
        });

        it(`${description}: as a group key`, function () {
            const actual = coll
                .aggregate([{$match: {caseId}}, {$group: {_id: dateTrunc, count: {$sum: 1}}}])
                .toArray();
            const wanted = [{_id: expected, count: copiesOfEachDate}];
            assert.eq(actual, wanted, description, {options, date});
        });
    });
});
