$server = Start-Process -FilePath ".\Debug\Service.exe" -PassThru
Start-Sleep -Seconds 2
try {
    $response = Invoke-WebRequest -Uri http://127.0.0.1:8080/hello -UseBasicParsing
    Write-Output "Response Status: $($response.StatusCode)"
    Write-Output "Response Content:"
    Write-Output $response.Content
} catch {
    Write-Output "Error: $_"
}
Stop-Process -Id $server.Id