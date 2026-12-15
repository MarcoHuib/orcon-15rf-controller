// Apple's trust evaluation (Security.framework: Safari, URLSession) with the device root as the only
// anchor, as after the owner installed and trusted it. Usage: sectrust <root.pem> <leaf.pem> <host> [epoch]
import Foundation
import Security

func der(_ path: String) -> Data {
    let pem = try! String(contentsOfFile: path, encoding: .utf8)
    let body = pem.components(separatedBy: "\n").filter { !$0.hasPrefix("-----") }.joined()
    return Data(base64Encoded: body)!
}
let args = CommandLine.arguments
let root = SecCertificateCreateWithData(nil, der(args[1]) as CFData)!
let leaf = SecCertificateCreateWithData(nil, der(args[2]) as CFData)!
var trust: SecTrust?
precondition(SecTrustCreateWithCertificates([leaf] as CFArray, SecPolicyCreateSSL(true, args[3] as CFString), &trust) == errSecSuccess)
SecTrustSetAnchorCertificates(trust!, [root] as CFArray)
SecTrustSetAnchorCertificatesOnly(trust!, true)
SecTrustSetNetworkFetchAllowed(trust!, false)
if args.count > 4 { SecTrustSetVerifyDate(trust!, Date(timeIntervalSince1970: Double(args[4])!) as CFDate) }
var error: CFError?
let ok = SecTrustEvaluateWithError(trust!, &error)
// The per-certificate failure keys Apple reports, e.g. NameConstraints or SSLHostname.
let details = (SecTrustCopyResult(trust!) as? [String: Any])?["TrustResultDetails"] as? [[String: Any]] ?? []
let reasons = Set(details.flatMap { $0.keys }).sorted().joined(separator: ",")
print(ok ? "accepted" : "rejected [\(reasons)] \(error.map { CFErrorCopyDescription($0) as String } ?? "")")
