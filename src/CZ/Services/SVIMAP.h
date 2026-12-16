#ifndef CZ_SVIMAP_H
#define CZ_SVIMAP_H

#include <CZ/Services/SVMail.h>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

/**
 * @brief An IMAP client (RFC 3501, and what its usual extensions add): an account's mailboxes and their messages.
 *
 * Every function blocks (network requests): call them off the UI thread, and an instance only
 * from one. They return false (or nothing) if they fail: see error(). After a network error the
 * connection is closed (see isOpen()), connect() again.
 *
 * Messages are told by their UID, which is theirs in a mailbox while its Selected::uidValidity is
 * the same.
 */
class CZ::SVIMAP
{
public:
    /// What a mailbox is for.
    enum class Role { None, Inbox, Drafts, Sent, Junk, Trash, Archive, All, Flagged };

    struct Mailbox
    {
        std::string name;           ///< Its path, as the server has it: what the other functions take
        std::string title;          ///< The last part of its path, for the user
        std::string parent;         ///< The name of the mailbox it's in, empty if none
        Role role { Role::None };
        bool selectable { true };   ///< It may have messages (else it only has other mailboxes)
        char separator { '/' };     ///< Between the parts of its path ('\0': it can't have others)
    };

    struct Status
    {
        CZ::UInt32 messages { 0 }, unseen { 0 }, uidNext { 0 }, uidValidity { 0 };
        CZ::UInt64 modSeq { 0 };    ///< Grows with any change, flags too (0: the server doesn't tell)
    };

    struct Selected
    {
        CZ::UInt32 messages { 0 }, uidNext { 0 }, uidValidity { 0 };
        CZ::UInt64 modSeq { 0 };
        bool readOnly { false };
    };

    /// A message, without its body.
    struct Message
    {
        CZ::UInt32 uid { 0 };
        std::vector<std::string> flags;     ///< "\\Seen", "\\Flagged", "\\Answered", "\\Draft", "$Forwarded", "$Junk"...
        CZ::UInt32 size { 0 };
        std::string received;               ///< "15-Dec-2026 10:30:00 +0000"
        std::string header;                 ///< The fields asked for, as they are
        std::string text;                   ///< The start of its body, as it is (it may be cut anywhere)
        bool attachments { false };
    };

    SVIMAP() noexcept;
    ~SVIMAP() noexcept;

    /// Anything fails as cancelled while @p flag is true.
    void setCancelFlag(const std::atomic<bool> *flag) noexcept;

    bool connect(const SVMailServer &server, const std::string &password) noexcept;
    bool isOpen() const noexcept;
    void disconnect() noexcept;

    /// The server has the extension @p capability (uppercase, e.g. "MOVE").
    bool has(const std::string &capability) const noexcept { return m_capabilities.contains(capability); }

    /// Why the last function failed.
    const SVMailError &error() const noexcept { return m_error; }

    bool list(std::vector<Mailbox> &mailboxes) noexcept;
    bool status(const std::string &mailbox, Status &status) noexcept;

    /// Opens @p mailbox: the functions below work on its messages.
    bool select(const std::string &mailbox, Selected &selected) noexcept;

    /// The UIDs that match an IMAP search (e.g. "UID 100:*", "SINCE 1-Jan-2026"), sorted.
    bool search(const std::string &query, std::vector<CZ::UInt32> &uids) noexcept;

    /// Calls @p fn with the flags of each message of @p uids (a set, e.g. "1:200,305").
    bool fetchFlags(const std::string &uids, const std::function<void(CZ::UInt32 uid, std::vector<std::string> flags)> &fn) noexcept;

    /**
     * @brief The messages of @p uids: flags, size, date, their @p fields ("FROM TO SUBJECT"), and
     *        the first @p textSize bytes of their body.
     */
    bool fetchMessages(const std::string &uids, const std::string &fields, size_t textSize, std::vector<Message> &messages) noexcept;

    /// The whole message, as it was sent. It doesn't mark it as read.
    bool fetchMessage(CZ::UInt32 uid, std::string &source) noexcept;

    /// Adds (or removes) @p flags ("\\Seen") to the messages.
    bool store(const std::string &uids, bool add, const std::string &flags) noexcept;

    using Moved = std::vector<std::pair<CZ::UInt32, CZ::UInt32>>; ///< UIDs: before, and in the other mailbox

    /// Moves messages to @p mailbox. @p moved: empty if the server doesn't tell.
    bool move(const std::string &uids, const std::string &mailbox, Moved &moved) noexcept;

    /// Deletes messages for good.
    bool erase(const std::string &uids) noexcept;

    /// Adds a message to @p mailbox, with @p flags ("\\Seen"). @p uid: 0 if the server doesn't tell.
    bool append(const std::string &mailbox, const std::string &flags, const std::string &source, CZ::UInt32 &uid) noexcept;

    /// @p title: what the user typed. @p parent: empty if it goes in none. @p name: the one it got.
    bool createMailbox(const std::string &title, const Mailbox *parent, char separator, std::string &name) noexcept;

    /// Changes its title. @p name: the one it got.
    bool renameMailbox(const Mailbox &mailbox, const std::string &title, std::string &name) noexcept;
    bool deleteMailbox(const std::string &name) noexcept;

    enum class Idle
    {
        Changed,    ///< Something did, in the mailbox selected
        Timeout,
        Woken,
        Failed
    };

    /**
     * @brief Waits for changes in the mailbox selected, up to @p ms or until @p wakeFd can be read.
     *
     * The server must have IDLE (see has()); they end it after 30 minutes.
     */
    Idle idle(int ms, int wakeFd) noexcept;

    /// "1:3,7" for { 1, 2, 3, 7 } (sorted).
    static std::string Set(const std::vector<CZ::UInt32> &uids) noexcept;

    /// The UIDs of a set ("1:3,7").
    static std::vector<CZ::UInt32> Uids(const std::string &set) noexcept;

    /// Names of mailboxes go in "modified UTF-7".
    static std::string EncodeName(const std::string &utf8) noexcept;
    static std::string DecodeName(const std::string &name) noexcept;

    /// @cond INTERNAL
    struct Value;
    /// @endcond

private:
    using Handler = std::function<void(const std::vector<Value> &response)>;
    bool command(const std::string &text, const Handler &untagged = {}, const std::string *literal = nullptr) noexcept;
    bool readResponse(std::string &raw) noexcept;
    bool failed() noexcept;

    std::unique_ptr<SVMailConnection> m_connection;
    SVMailError m_error;
    std::set<std::string> m_capabilities;
    CZ::UInt32 m_tag { 0 };
    std::string m_tagged;           // The text of the last command's answer ("OK [UIDNEXT 3] done")
    std::vector<std::string> m_texts; // And of the OKs before it
};

#endif // CZ_SVIMAP_H
